# helmsman 设计文档

状态：v0.1 草案（2026-12-10）
适用范围：整个项目。改动本文件需在提交信息里写明理由。

---

## 0. 一句话

一个 PID 1 服务管理器：**单线程、纯 C、Linux only、运行时依赖只有 libc。**

掌舵的人管船，它管服务：谁先开、谁出事谁接管、出事之后怎么收场。

---

## 1. 总原则

1. **能力学 systemd，语义学 dinit，兼容性一个都不承诺。**
   要它的 socket/timer 激活模型，要它的 unit 分类型；不要它的 target 体系、不要它的 job 状态机、不要"能直接吃 systemd 的单元文件"这种承诺。
2. **不做限制与隔离，只做授权与归档。**
   capabilities 是给权限，cgroup 是给归位，都不是沙箱。
3. **PID 1 必须小，且唯一不可重启。**
   能重启的东西绝不塞进 PID 1。logind、总线、都会话管理全部外部化。
4. **单线程，无锁。**
   并发来自事件循环，不来自线程。这条同时删掉了整类 bug（死锁、锁序、唤醒丢失），也是差分测试可行的前提。
5. **每个文件一个职责，依赖单向。**
   上层可以调下层，下层不反向，不出现环。
6. **错误方向要安全。**
   配置解析出错一律拒绝加载；策略值写错一律降级到最严格的那一档，绝不悄悄放松。

---

## 1.5 六层模型对照（L1–L6）

一张外来的分层图（L1 生命周期 / L2 激活结果 / L3 服务管理 / L4 事务与 Job / L5 Job 结果 / L6 执行与恢复）被拿来要求"重构成这种模型"。先把落点写清楚，因为这张图里只有一层是真的空的，其余五层早已散在代码里 —— 照着图再加一遍，就是把已有的东西做第二遍。

| 层 | 这份代码里的落点 | 状态 |
|---|---|---|
| L1 生命周期四态机 | `src/service/state.c`（唯一写者，45 格矩阵在 `tests/unit/test-state.c`） | 已有 |
| L2 激活结果 | `hs_svc_runtime.reason` + `hs_stop_cause` + `hs_svc_status`（判决随那次退出走）；没有请求者的启动另有独立的 `activation <unit> cause=… result=… age=…` 行（`src/service/outcome.c`，§9.1），与 job 结局行共用 `hs_service_outcome()` 一个判词 | 已有 |
| L3 依赖调度 | `src/service/deps.c`（建边）+ `gate.c`（唯一读者） | 已有 |
| L3 事件模型 | `hs_loop` + signalfd / netlink / notify / socket / timer 六类源 | 已有 |
| L3 进程监督 | `spawn-main.c` / `reap.c` / `supervise.c`（只报事实，不判状态） | 已有 |
| L3 就绪判定 | `Ready=` + `deadlines.c`（统一启动预算，三态） | 已有 |
| L3 资源生命周期 | `dirs.c`（Runtime 随代回收、State/Cache/Logs 不回收，`dirs_remove_pending` 管时机） | 已有 |
| L3 故障传播 | `Gate=` 的 `dep_missing`/`deps_incomplete` → `HS_EV_DEP_FAILED`；`Bound=` 的停止边 | 已有 |
| L4 事务规划 | 一次扫描 = 一个提交点（`sup->loading`：期间只 `link_deps()`，`hs_deps_notify()` 只在末尾一次） | 已有（不是对象） |
| L4 Job 创建与调度 | job 是一张**自己的表**：`struct hs_job`（`src/control/waits.c`），有号码、有寿命、有结局，寿命不随连接结束（`listener` 可为空）。但 `phase` 仍读单元，没有 job 自己的状态机；调度仍是状态机 + 门控。停车位是同一族的对象：`struct hs_park`，一次 `stop` 换一次 `start`，带号码（`src/service/park.c`） | 语义已有，job 状态机不做 |
| L4 Job 仲裁 | 状态机的事件表：`STARTING` 收到 `STOP` 就是取消，`STOPPING` 收到 `START` 就是排队（`-EBUSY` + `start_pending`） | 已有 |
| L4 Job 合并与替换 | 幂等：`HS_EV_START` 在 `STARTED`/`STARTING` 上返回 `-EALREADY`，不产生第二个请求 | 已有 |
| L4 取消与回滚 | `cancel <id>`：排队的取消撤掉单元上的停车位（等它的客户端一起收到 `the request was cancelled`），已经试过的就是一次 `stop`；已经起来的代不能回滚 | 已有；回滚不做 |
| L5 Job 结果 | 与被管单元共用一套词。排队的 `start` 把连接 hold 住，答在排队那次启动落地时（`hs_ctl_on_state_word()`）；`status` 多一个 `wait="…"` 说清在等什么 | 已有（不另立词表） |
| L6 超时与 Deadline | `deadlines.c`：启动预算三态、`TimeoutStopSec`、`WatchdogSec`、`Reach=` | 已有 |
| L6 重试/重启/恢复 | `Restart=` / `RestartSec=` / `RestartLimit=`+`Interval` / `RestartPreventExitStatus=` / `OnFailure=` / `Chain-to=`。**重试就是 `Restart=` 对“从未跑起来的启动”也成立**（`exec-failed` / `start-failed` / `timed-out`），同一条 `RestartLimit=` 上界，不另设键 | 已有 |
| L6 并发限制 | 服务槽位池（`HS_SUPERVISOR_MAX_SERVICES` + `HS_SUPERVISOR_UNIT_RESERVE`），`Accept=yes` 走实例上限 | 已有 |
| 横向：状态与事件记录 | `hs_log` 文本日志 + `subscribe` 事件流（`HS_EVT_*`），无二进制 journal | 已有（不持久化） |
| 横向：执行协调 | 单线程事件循环，无锁无队列（总原则 4） | 已有 |
| 横向：持久化 | **不做**：管理器不重启，状态不需要跨进程复活 | 不做 |

### 这张图上我们不采纳的两件事

1. **job 对象 / job 队列表**。图里要求"依赖图、事务图、Job 队列三张图不能合并"。我们只有依赖图（`deps.c`）一张；事务图与 Job 队列的**信息**已经全部存在于依赖图 + 四态机 + 一个 `hs_service_wait()` 词里 —— 把同一份信息再抄成两张图，是三个真相源，不是三个模型。**采纳 job 的语义（有结果、可取消、可合并、要仲裁），采纳 job 作为记录，不采纳 job 作为机器**：`list-jobs` 打印的就是这张表（§9.1.1），表有号码、有结局、寿命独立于连接。`phase` 目前从单元推导（单元还在停，所以这次启动还没试过），下一步由 job 自己持有、在"操作真的开始"那一刻翻转——**变的是谁记账，不变的是服务状态只有四态机一个写者**，两条权威的边界见 §9.1.2。
2. **回滚（Rollback）**。启动到一半失败，能做的只有"把这次请求拉起来的东西停掉"，做不到把现场恢复成没动过 —— 已经跑过的 `RunBefore=`、已经建过的 runtime 目录、已经绑过的端口都留了痕。所以这一格写成取消 + 收尾，不写回滚，也不假装有事务原子性。

### 三条不变量（谁违反谁就是 bug）

1. 只有 `state.c` 写四态；进程监督只报事实（`reap.c` 拿到 wait status，判定在状态机）。
2. 只有提交点改图：`sup->loading` 期间只重建边、不 `notify`；批量改动结束才通知一次。
3. 一个请求只有一个理由：`hs_service_wait()` 是"为什么还没起来"的唯一出口，三个标志不许各说各话（`test-control.c` 的 `wait-words` 格钉住优先级 stop > conflict > deps，`unit-line` 格钉住它出现在 `status` 那一行里；`stop-restart.sh` 钉住"排队在停机后面"的应答不许早于单元真的起来，被后来的 `stop` 取消时答的是取消而不是 ok）。

---

## 2. 明确不做的事

写在最前面，因为这类东西最容易被后来的人"顺手加上"。

| 不做 | 理由 |
|---|---|
| `ProtectSystem` / `ProtectHome` / `PrivateTmp` / `ReadWritePaths` | 沙箱。服务看到的必须是真实环境，否则会出现"系统里能跑、被管着跑不了" |
| `seccomp` 系统调用过滤 | 同上，且要维护一份系统调用白名单，长期必然腐化 |
| 各类 namespace 隔离 | 同上 |
| capability 白名单剥夺、`RestrictAddressFamilies` | 这是"减权限"，我们只做"加权限" |
| cgroup 资源限制（CPU/内存/IO 配额） | 我们只用 cgroup 做归位和收尸 |
| `.automount` / autofs | 要监听内核消息、维护超时卸载、处理挂载点占用竞态，复杂度远超收益 |
| systemd target 体系、`isolate` | 用 internal 服务（无进程的状态节点）代替 |
| job 自己的状态机、合并/替换作为独立操作、`--no-block` | 用"请求 id + 事件 + 目标状态"代替，见 §9；`list-jobs` 打印 job 表（有号码、有寿命、有结局），但状态仍只有单元那一份 |
| `LoadCredential=` / `$CREDENTIALS_DIRECTORY` | 沙箱家族 |
| journal 二进制日志格式 | 我们走文本日志，不假装兼容 |
| D-Bus 协议实现 | 归 logind 仓库，本仓库只留一个极薄的激活客户端 |
| 图形/plymouth/udev/tmpfiles 集成 | 与"小"矛盾 |
| 非 Linux 平台抽象层 | 只跑 Linux，就写 Linux |

**兼容但不承诺的部分**：环境变量级的 systemd 协议（`$NOTIFY_SOCKET`、`$LISTEN_FDS` 等）我们**精确兼容**，因为它们只是"变量 + socket 路径"，零依赖、收益极大。这与"不做沙箱"不冲突。

---

## 3. 语言与构建

### 3.1 语言

- 以 **C23** 书写，兼容层保证 **C18** 可编译。
- 兼容层 `core/compat.h` 强制 include，提供 `nullptr` / `static_assert` / `alignas` / `alignof` / `thread_local` / `constexpr` 的降级定义。
- 代码中不得直接依赖 C23 独占语法；新特性只能出现在兼容层已覆盖的清单内。

### 3.2 双 libc，单套代码

**一个代码库、一套 Meson 配置，没有任何 glibc/musl 分支。**

- 禁用 `_GNU_SOURCE`。一旦打开，glibc 扩展会悄悄渗入，musl 下必然编译失败。
- 禁用清单：`error.h` / `argp` / `%m` / `secure_getenv` / `execvpe` / `program_invocation_name` / `qsort_r` / `pthread_*_np` / `strdupa` / `asprintf`（用自有封装）。
- `strerror_r` 在 GNU 与 POSIX 下返回值语义不同，一律不直接用，走 `util/strerror.c` 里的薄包装。
- 验证矩阵：`glibc+gcc` 与 `musl+clang` **每次提交都编**，任何一边失败即视为 bug，不许用 `#ifdef` 逃。

### 3.3 零警告

`-Werror` 是硬要求，不是目标。

```
-Wall -Wextra -Werror
-Wmissing-prototypes -Wstrict-prototypes -Wold-style-definition
-Wshadow -Wpointer-arith -Wcast-qual -Wwrite-strings
-Wformat=2 -Wformat-security -Wundef -Wvla -Wswitch-enum
```

不开 `-Wconversion`：`uid_t`/`gid_t`/`size_t` 混用处噪声会逼出大量强转，反而藏住真正的截断。

`-Wmissing-prototypes` 与"头文件即契约"是一体的：没有原型就是错。

### 3.4 文件行数

**任何源文件不得超过 700 行**，软上限 500。

Meson 里挂一个行数检查，超限即构建失败。检查范围是**所有写下来的文件**，包括 `include/**.h`、`tests/**.c`、`tests/**.sh`——编译器不看的地方，正是上限被悄悄突破的地方。纯数据表（如字段表、信号名表）单独成文件，不受"一个文件一个职责"的苛刻解释约束，但需在文件头写明理由。

### 3.5 构建变体

| 变体 | 用途 |
|---|---|
| `glibc` 动态 | 默认开发与发行版 |
| `musl` 静态 | 容器、initramfs、嵌入式 |
| `glibc + libcap` | capabilities 支持 |

可选子系统一律用构建选项（`-Dcapabilities=enabled`），不用配置头，保证不同构建目录之间不会串用陈旧对象。

---

## 4. 目录结构

```
helmsman/
├── meson.build                 顶层：选项、全局参数、子目录
├── include/helmsman/           对外头文件（模块契约）
├── src/
│   ├── main/                   入口、参数、PID 1 引导、主循环
│   ├── core/                   基础设施：事件循环、容器、字符串、日志底层
│   ├── env/                    环境变量块与替换
│   ├── graph/                  依赖图、拓扑排序、环检测
│   ├── service/                服务记录、状态机、监督、重启决策
│   ├── unit/                   单元加载器（INI 解析、字段表、语义检查、安装：enable/mask）
│   ├── mount/                  fstab 导入、挂载单元、挂载探测
│   ├── boot/                   早期启动阶段机
│   ├── ipc/                    控制协议、通知协议
│   ├── log/                    日志路由、console 状态行
│   └── sys/                    内核接口：/proc、signalfd、cgroup、caps
├── tools/                      helmsmanctl / -check / -monitor / -notify
├── tests/
│   ├── unit/                   纯函数与模块级
│   ├── integration/            unshare -Urm 下的真 syscall 测试
│   ├── qemu/                   真内核、真 PID 1
│   └── longrun/                起停 churn、fd/RSS 趋势
├── docs/                       本文档、协议、偏差清单
└── man/
```

### 依赖方向（单向，允许调用下层）

```
tools ──► ipc(client) ──┐
                        ├──► service ──► graph ──► unit ──► core
main/daemon ─► ipc(srv) ┘        │                        ▲
        │                        ├──► mount ──────────────┤
        └──► boot ───────────────┴──► sys ────────────────┘
                        env ◄── 所有层可用
```

`core` 不认识"服务"；`service` 不认识"协议"；`boot` 不依赖 `service`（早期启动时服务模型尚未初始化）。

### 可执行文件

数量对齐 dinit：**核心四个 + 关机执行器一个**，安装目录里只有五个实体文件。

| 可执行 | 对应 dinit | 职责 |
|---|---|---|
| `helmsman` | `dinit` | 管理器本体；`--supervise` 为用户实例，无参为 PID 1 |
| `helmsmanctl` | `dinitctl` | 控制客户端 |
| `helmsman-check` | `dinit-check` | 离线/在线配置检查 |
| `helmsman-monitor` | `dinit-monitor` | 事件订阅输出 |
| `helmsman-shutdown` | `shutdown` | 关机脚本执行器；PID 1 做完收尾后 `exec` 它运行发行版脚本 |

`helmsman-notify`（约 30 行，往 `$NOTIFY_SOCKET` 发 `READY=1` 之类）**以硬链接形式挂在 `helmsmanctl` 上**，通过 `argv[0]` 分派。这样既保证 shell 脚本能一行调用，又不在安装目录里多出一个文件——实体文件仍是五个。

关机执行器单独存在的理由与 dinit 相同：`reboot(2)` 前后的收尾逻辑、发行版脚本、错误上报都发生在 PID 1 之外，塞进主程序只会让"能重启的东西"和"不能死的东西"混在一起。

---

## 5. unit 模型

### 5.1 四种 kind

| kind | 有进程 | 状态 | 说明 |
|---|---|---|---|
| `service` | 是 | stopped/starting/running/stopping | 实际的服务 |
| `socket` | 否 | closed/listening/failed | 监听套接字，触发对应 service |
| `timer` | 否 | disarmed/armed/triggered/failed | 时间触发对应 service |
| `mount` | 否（走 syscall） | unmounted/mounting/mounted/failed | 含 `is_swap` 标记 |

另有 **internal 服务**（`service` 的一个类型，无进程、只有状态），用来当屏障节点，例如 `local-fs`：所有本地挂载完成后它变为 started，其它服务 `Ask=` 它即可。

### 5.2 字段表驱动

所有字段定义在**一张表**里（`src/unit/field.c`），解析、默认值、语义检查、`--fields` 帮助四件事都读这张表。加字段只改一处。

```c
struct hs_field {
    const char *section;   /* "Unit" / "Service" / "Socket" / "Timer" / "Install" */
    const char *name;      /* "Requires" */
    enum hs_field_kind kind;
    size_t offset;         /* into struct hs_service_config */
    const struct hs_field_choice *choices; /* HS_FIELD_ENUM only */
    const char *help;      /* one line for --fields */
};
```

**键名只有一套拼写，是我们自己的**：描述状态的词从四态机里长出来（§6.6），描述资源的词沿用 systemd 的拼写；哪 14 个键的含义与 systemd 不同见 §6.4。

**INI 方言，按已实现的行为写，不按愿望写**：

- 节只有 `[Unit]` / `[Service]` / `[Socket]` / `[Timer]` / `[Mount]` / `[Install]`，**大小写敏感**。写成 `[service]` 是**错误**，不是警告：节是命名空间，名字写错就等于把整节丢掉的键一起丢掉（`Order=after `、`Gate=`、`Restart=`），而单元照样能启动。`helmsman-check` 对这种文件必须给非零退出码，否则"检查通过"和"意思被丢了一半"会同时成立。诊断会补一句 `did you mean [Service]?`，行号指向段头那一行
- `[X-...]` 是**声明过的不认识**：整节静默忽略，不产生任何诊断。单元带自己的注记（`[X-Trace]`、`[X-Owner]`）必须能被加载，和"拼错了"要分得开——前缀就是那个分界线
- 键名大小写敏感，所以 `ready=` 与 `Ready=` 是两件事：前者是未知键，报错并提示最近的键名（编辑距离 ≤ 2）
- 值是 `=` 之后的整行，去掉首尾空白。**不展开变量、没有续行**：行尾的 `\` 是字面反斜杠，不是"下一行接着来"
- 注释只认行首的 `#` 和 `;`；`Run=/bin/foo # x` 里 `#` 是参数
- 列表键重复出现 = 追加；单值键重复 = 后者生效，并给一条 `key repeated, the last value wins` 警告
- **空值就是清空**：`Key=` 把单值键变回未设置、把列表键清空。这是唯一能让单元"取消"自己前面几行的写法
- 值里出现 NUL 字节直接拒绝；行长度没有硬上限
- `Run` 的切分规则（`src/unit/cmdline.c`）：
  - `"..."` 分组，内部只认 `\"` 与 `\\` 两个转义
  - `'...'` 分组，内部**没有任何转义**（`\` 就是反斜杠）
  - 引号可以从半个词中间开始：`ab"cd ef"gh` 是一个参数 `abcd efgh`
  - 引号外 `\` 只对 `"` `'` `\` 和空白生效；其余如 `\n` 保留反斜杠，**不猜 C 转义**
  - 空引号 `""` 是一个长度为 0 的参数，`argv[0]` 为空则拒绝
  - 引号未闭合 = 加载期错误，报"the command line ends inside \"...\""，不是等到第一次启动
  - 切分结果放在 `cfg->cmd`（一块内存 + NULL 结尾的 `argv`），子进程直接 `execv`，不在 fork 之后重新解析
  - **`RunBefore=` 是一个列表键，每行一条命令**，按书写顺序执行；切分推迟到每次 spawn（`hs_cmdline_split` 在子进程 fork 之前），因为准备命令短命、不值得在加载期占一份 argv
  - **`RunStop=` 走同一个函数、同一套规则**，结果放 `cfg->cmd_stop`。两把键一条规则，不是两份实现：写 `RunStop=` 的人能用 `Run=` 能用的每一种引号，检查器报的也是同一句话

**明确不做**：行尾注释、行尾 `\` 续行、`%` 说明符、`+`/`-` 前缀赋值、引号内的变量展开与管道。`Ready=` 目前只认 `spawn` / `exec` / `exit` / `none` / `notify` / `pid`；`dbus` 是路线图，不是现状。

### 5.3 未知键

**默认报错**，并给出"你是不是想写 `xxx`"（编辑距离）。`--lenient` 才降级为警告。

### 5.4 安装：enable / disable / mask / unmask

两个目录，一条优先级规则：`/etc/helmsman` 是管理员的，`/usr/lib/helmsman` 是包的；同名时 `/etc` 赢。`mask` 之所以能不碰包里的文件，全靠这一条。

```c
struct hs_unit_dirs { const char *etc; const char *lib; };
```

四个动词只做文件系统的事（`src/unit/install.c`），不碰监督器，所以每个规则都能在临时目录里测：

| 动词 | 做什么 | 拒绝什么 |
|---|---|---|
| `enable` | 对每个 `WantedBy=W` 建 `<etc>/W.wants/<unit>` | 单元不存在、被 mask、没有 `WantedBy=`、`W` 里有 `/`、`W` 以 `.target` 结尾（没有 target，且 `AtBoot=` 已经决定开机） |
| `disable` | 删掉 `<etc>/*.wants/<unit>` | 名字里有 `/`；"本来就没启用"是成功，不是错误 |
| `mask` | `<etc>/<unit>` → `/dev/null` | 该位置是**真文件**时报 `real file` 并保持原样 |
| `unmask` | 删掉指向 `/dev/null` 的链接 | 没被 mask 时返回成功 |

三条落地细节：

- **链接目标**：单元在 `/etc` 里用相对目标 `../<unit>`（整棵树拷走仍然对）；在 `/usr/lib` 里用绝对路径（`/etc` 里的链接不该指向一个"相对于它自己"的位置去猜）。和 systemd 的做法一致。
- **`WantedBy=` 的值原样当目录名**，`W` 后面只加 `.wants`：`WantedBy=local-fs.service` 建 `local-fs.service.wants`。代码里没有任何一处给名字补 `.service` 后缀（读取端 `hs_unit_wants_links()` 用同一份拼法），所以不存在"写的时候加、读的时候不加"的错位。
- **启用链接在加载期变成 `Ask=`**（`src/service/units.c`）：扫描目录后，对每个单元读它自己的 `<unit>.wants/`，把里面存在的单元名追加进 `cfg.wants`。链接指向一个还没加载的单元时打一行警告，不替它编一个单元出来。

**mask 在加载期的含义**：`<etc>/<unit>` 是指向 `/dev/null` 的符号链接 = 运维明确关掉了它。扫描时记为 masked 并**跳过**，而不是当成坏文件报语法错——把明确关掉的东西读成"文件坏了"，是把运维的决定变成噪音。

**这条边界要说清**：控制面的 `enable`/`disable`/`mask` **只改磁盘**，运行中的依赖图不变（和 systemd 要 `daemon-reload` 同理）。下次加载（重启，或 `load`/`unload` 触发重连）才生效。改内存图而不改磁盘、或反过来，都会让"看到的状态"和"文件里的状态"分叉，那是比"要 reload"更糟的毛病。

---

## 6. 状态机

### 6.1 service 四态

```
SS_STOPPED ⇄ SS_STARTING → SS_STARTED ⇄ SS_STOPPING → SS_STOPPED
```

对外报五种状态：`failed` 不是第五个态，是"`stopped` 且停止原因属于失败类"的**派生结果**。

```c
typedef enum {
    SRD_NORMAL, SRD_DEPRESTART,          /* 正常 */
    SRD_DEPFAILED, SRD_FAILED,           /* 失败 */
    SRD_EXECFAILED, SRD_TIMEDOUT,
    SRD_TERMINATED, SRD_TERMINATED_FAILED
} stopped_reason_t;

static inline bool is_failure(stopped_reason_t r) {
    return r == SRD_DEPFAILED || r == SRD_FAILED || r == SRD_EXECFAILED
        || r == SRD_TIMEDOUT  || r == SRD_TERMINATED_FAILED;
}
```

**判决者只有这一张表。** 每一次转移都问 `hs_state_apply()`，非法格由它返回 `-EPERM`/`-EALREADY` 并自己记日志；调用方不得在问表之前用 `if (state != X) return` 自行短路——短路一次，表里那一格就永远问不到，"这一格是什么"也永远测不到。同一个缺陷已经出现过两次（`hs_supervisor_start()` 对 STARTED 的重启、`report_ready()` 对重复 `READY=1` 的幂等），所以它是一条规则而不是一次教训：副作用（清标志、解除定时器、关 fd）只能排在转移**之后**，`-EALREADY` 必须是静默的成功而不是一条警告。

好处：转换矩阵只有 4 个状态 × 11 个事件，可穷举测试；`failed` 永远不需要"往哪儿转"。

**`exec-failed` 只说它真说的那件事**：`fork`/`exec` 失败，或者 `RunBefore=`/`RunAfter=` 那条命令自己失败。启动路上"进程还不存在"的失败有自己的词 `start-failed`：`RuntimeDirectory=` 建不出来、socket 的 `bind(2)` 被拒、`mount(2)` 拒绝挂载。这三者都没有 `exec` 可失败，用 `exec-failed` 说它们，是拿一个从未发生的步骤给失败命名——`.mount` 尤其，它一生都没有进程。`hs_state_is_failed()` 把 `start-failed` 与 `exec-failed` 一样算失败（`Restart=on-failure` 因此也认它）；`status` 对 `.mount` 不打印这个词（它打印 `mount(2)` 的 errno 名），对 socket/timer 打印 `start-failed`。

失败类原因**带着它的事实一起落下**：`exec-failed` 记住 `RunBefore=` 的真实退出码或信号（fork 都没成功时才是空的），`timed-out` 记住它是启动预算还是停止预算用完。原因词说"哪一类失败"，`rt.last` 说"哪一次"——只留前者等于把最有用的一半丢掉。

### 6.2 状态不能就地修改

每一次状态变化都**入队**，每个循环迭代只处理一步。

两个队列：`transition`（本服务的状态推进）与 `propagation`（依赖/被依赖的连锁反应）。

理由：服务停止 → 依赖方启动 → 依赖方失败 → 又回到第一个服务，这条链必须按序走，否则会出现三个以上服务才暴露的重入 bug。

### 6.3 其他 kind 的状态

按 kind 各自定义，不塞进同一个枚举。对外报告时统一格式。

### 6.4 方言差异表：这 14 个键的含义不是 systemd 的

这套语法不是 systemd 的（§7.1 讲为什么，§6.6 讲旧拼写怎么迁移）。但"不是 systemd 的"有两层：一层是**名字不同**，一层是**同名不同义**。两层都会让人踩空，第二层更坏——`KillMode=` 这个名字在两边都收 `process` 和 `control-group`，可默认值一边是 `process`、一边是 `control-group`，跟着名字走的用户不会收到任何提示，直到子进程在 stop 之后还活着。

所以每个"含义不属于 systemd"的键，注解只写在 `src/unit/field.c` 的那一行里：`origin`（`systemd` / `dinit` / `own`）加一句 `diverges`。`helmsman-check --fields` 原样打印这两样（`[own]`、`[dinit]`、`[systemd]` 前缀），**下面这张表是那句注解的复述，不是第二个副本**。`tools/check-semantics-doc.py` 在 CI 里对拍两边的键集合与归属：多一个、少一个、归属不一致都是红的。想改语义就改 `field.c`，然后让这张表跟上；只改这张表，CI 会告诉你它已经过时。

| 键 | 归属 | 与 systemd 之差 |
|---|---|---|
| [Unit] Order | own | systemd 拆成 `After=` 与 `Before=` 两个键；这里是一个关系读两个方向。`Order=after` 参与启动闸门，所以一条 `Order=after` 环在加载期就是错误，systemd 只拆掉一条边继续走 |
| [Unit] Gate | own | systemd 的 `Requires=` 是同一个闸门，但在目标被显式停止时也停下本单元、且不排序；这里隐含排序、不传播停止，且闸门环在加载期拒绝。dinit 的 depends-on 在这套词汇里是 `Bound=` |
| [Unit] Bound | systemd | 它同时就是 dinit 的 depends-on：闸门、排序、停止边三者合一 |
| [Unit] Ask | systemd | 不等：目标被请求启动，本单元立刻往下走；dinit 的 waits-for 会等那次启动尝试结束 |
| [Unit] Chain-to | dinit | 从控制面请求的停止不接续，dinit 在那里也沿链走；没人请求过的结束一定接续 |
| [Unit] Reach | own | dinit 的 depends-ms 同义；systemd 完全没有对应物 |
| [Service] Ready | own | systemd 用六个 `Type=` 值回答同一个问题；它的 `internal` 这里叫 `none`（systemd 会用 target，而这里没有 target）。`Ready=exit` 拒绝 `Restart=always`，systemd 的 `Type=oneshot` 配上 `RemainAfterExit=` 则允许 |
| [Service] Run | own | systemd 的 `ExecStart=` 背后有一个会展开的 shell；这里没有展开，前导 `-` 是错误而不是"忽略失败"（§6.5） |
| [Service] KillMode | dinit | 默认 `process`（只打主进程），这是 dinit 的规则；systemd 默认 `control-group`，子进程会活下来 |
| [Service] Restart | own | 只有 no、on-failure、always；没有 on-abnormal/on-watchdog，看门狗到点已经算失败；`Ready=exit` 不许 always |
| [Service] StandardOutput | own | 值域是自有的（none/console/pipe/file:/append:），systemd 的 journal、tty、socket 直接拒绝，不悄悄映射成 none |
| [Service] StandardInput | own | inherit 是自有的；tty 归 RunAsConsole=，data 与 socket 是这里不做的通道交接 |
| [Service] AtBoot | own | systemd 没有这个键：那边开机启动由 target 与 enable 链接驱动。这里目录里的单元开机就起，不需要 enable |
| [Install] WantedBy | systemd | 这里没有 target：载入器接受 `*.target` 这个名字但什么也不做，`enable` 直接拒绝并说明"目录里的单元自己开机就起（`AtBoot=`），没有东西可链" |

### 6.5 三种写不下去的拼法，以及"说了要有人听见"

方言差异表说的是"含义不同"；这一节说的是"根本没有含义"。systemd 的 Exec 行上有三种东西，这里既不能解释也不能照抄——照抄的后果不是报错，而是**程序收到了它**：

- **前导 `-`**（`Run=-/bin/false`，"失败也当成功"）：没有 shell，每个 Exec 的退出状态都要记进 `rt.reason`，"忽略"这件事没有落脚点。所以它是 **ERROR**。`Run=`/`RunStop=`/`RunReload=` 走 `check_command()`，`RunBefore=`/`RunAfter=`/`RunStopPost=` 走 `hs_unit_check_lines()`：三条列表键从不到达前者，这正是旧行为里它们被"接受然后 exec 一个字面量 `-/bin/false`"的原因。前导 `-` 一旦成立就 return：同一行不再报"必须是绝对路径"——一个错误一条理由，三个错误教人不再读第二个。
- **`%%`**：systemd 里它是"一个百分号"，这里没有任何展开，于是程序收到两个。**WARN**，提示写单个 `%`。`%%%` 只报一次：那对 `%%` 才是错，第二个 `%` 是同一个错再看一遍。降成警告是因为 `${dir%%:*}`——shell 去掉后缀的写法——是 `%%` 最常见的合法出身：把它当错误拒掉，就是拒掉一份正确的单元。
- **单个 `%x` 与 `$x`**：**WARN**，不是 ERROR。`date +%Y`、`printf %s`、`awk '{print $1}'` 里这些都是普通参数，按错误拒掉会拒掉一批本来正确的单元。警告说的是实话：systemd 会展开，这里原样传给程序。`$` 只在后面跟着 `{`、`_`、`$` 或字母时才算（`$1`、行尾的 `$` 是文本），`awk` 的字段引用因此会被提醒一次——这是"愿意提醒"的代价，写在提示里，不靠读者猜。

规则都住在 `src/unit/dialect.c`，两个出口是 `hs_unit_check_dialect()`（管一行）与 `hs_unit_check_lines()`（管一列）；severity 的取舍写在文件头，因为它是这条规则唯一难的部分。

**"说了要有人听见"是同一件事的另一半。** 在这个批量之前，WARN 只在 `helmsman-check` 里可见：`ctl load` 只回 `loaded x`，开机扫描只在拒绝时打 `first_error()`。于是"键重复，后者生效"这条警告在任何运行时路径上都等于不存在。现在三条路径都出声：

| 场景 | 谁说话 | 说什么 |
|---|---|---|
| `ctl load` 成功但有 WARN | `hs_ctl_format_load_reply()`（`src/control/list.c`） | `loaded x (warning: <message> (<hint>)) and N more warning(s)` |
| 开机扫描成功但有 WARN | `log_warnings()`（`src/service/loading.c`） | `unit x:4: key repeated, the last value wins` |
| 链接期发现依赖环 | `hs_supervisor_cycle()` 存下的名字 | `ctl load` 的同一行末尾追加 `(dependency cycle: a.service -> b.service)`；`ctl start` 失败时 `dependency failed` 后面同样带上环 |

跨键判决（"Restart=always on Ready=exit"）是在文件读完以后下的，没有哪一行属于它。所以回复与日志都**不打印 `line 0:`**：假装它有行号，比不打印更坏。错误回复同时带上 hint——hint 才是"那改用什么"的地方，让操作员为此再去跑第二个工具是没必要的。

这一节的每一条都有两层测试：`tests/unit/test-dialect.c` 钉住矩阵本身（`%%%`、行尾 `%`、`$1`、`${A}`、`-` 在中间、NULL 行、空列表），`tests/integration/semantics.sh` 钉住它对操作员的样子（被拒的单元不留在表里、拒绝文案点名键与拼法、按 hint 改完真的能载入、`%Y` 与 `$HOME` 原样到程序手里、重复键"后者生效"由重启计数证明）。哪条规则被删掉，`tools/mutate-semantics.py` 里对应的一次变异会让**指名的那一格**先失败——CI 也跑它，因为变异存活意味着存在一条没人会读到的警告；变异不编译不算抓住。

### 6.6 为什么换方言，以及旧拼写怎么迁移

§6.4 说的是"同名不同义"，这一节说的是**名字本身**。前两节的方言仍然是 systemd 的拼写：`Type=`、`RemainAfterExit=`、`Requires=` / `Wants=` / `BindsTo=` / `PartOf=` / `After=` / `Before=`、`Exec*`。它们能用，但它们不是从这台机器的状态机里长出来的，代价是每次读单元文件都要先把 systemd 的模型摘掉。

**问题不在词，在于词描述的模型不一样。** systemd 的键是按"它怎么实现"起的名字：

- `Type=` 这个名字说的是"类型"，可它真正回答的是"什么时候算 `started`"。六个值里有三个（`simple` / `exec` / `oneshot`）的区别只是"谁在什么时候说这句话"，而 `internal` 根本不是类型，是"没有进程"。
- `Requires=` / `Wants=` / `BindsTo=` / `PartOf=` / `After=` / `Before=` 六把键，其实只描述两种关系：**闸门**（谁能拦住启动）与**停止边**（谁跟着谁停），外加一条纯粹的排序。六把键的九种组合里，有三种组合没有名字（"闸门但不等"、"停止边但不排"），两种名字在两边指两件事（`Requires=` 在 systemd 里不排序，在这里排序）。
- `Exec*` 的五个键名把"生命周期位置"写进了键名（Pre/Post），而机器里只有两个时刻：进程存在之前、之后。

**我们的机器只有这些东西**：四个状态（`stopped` / `starting` / `started` / `stopping`）、六类事件（start 请求、spawn 成功、ready、exit、stop 请求、deadline），没有 job 队列、没有第五个状态、没有 target。所以键的数量应该等于关系的数量，键的名字应该等于机器里的词。

| 旧拼写 | 新拼写 | 机器里的那句话 |
|---|---|---|
| `Type=simple\|exec\|notify\|oneshot\|forking\|internal` | `Ready=spawn\|exec\|notify\|exit\|pid\|none` | "started 这个词在这一行是什么意思" |
| `RemainAfterExit=` | `Stay=` | "没有进程了，还算 started 吗" |
| `Requires=` | `Gate=` | "谁能拦住我离开 starting" |
| `BindsTo=` | `Bound=` | "闸门 + 跟着它停" |
| `PartOf=` | `Follow=` | "只跟着它停，不拦我" |
| `Wants=` | `Ask=` | "请求它启动，不等" |
| `Depends-ms=` | `Reach=` | "它达到过一次 started 就够" |
| `RequiresMountsFor=` | `GatePath=` | "闸门的主语是一个路径" |
| `After=` / `Before=` | `Order=after a, before b` | 一个关系读两个方向 |
| `AutoStart=` | `AtBoot=` | "开机扫描要不要起我" |
| `ExecStart` / `Pre` / `Post` / `ExecStop` / `ExecStopPost` / `ExecReload` | `Run` / `RunBefore` / `RunAfter` / `RunStop` / `RunStopPost` / `RunReload` | 同一个程序，两个时刻 |

**不换的键**也在这一条线上：`Environment=` / `WorkingDirectory=` / `Restart=` / `RestartSec=` / `TimeoutStopSec=` / `StandardOutput=` / `StandardInput=` / `Limit*` / `*Directory=` / socket 与 timer 的两个段。它们描述的是**资源**（文件、环境、限制、地址、时钟），不是状态；资源的名字在 systemd 里没有撒谎，换掉只换来一百处 churn 和一次拼错的机会。这是这套方言的边界：**描述状态的词是我们的，描述资源的词是大家的。**

**旧拼写不留别名。** 一个键有两套拼写就是两套文档、两套报错、两套测试，而写错的那一套会静默变成"未知键"。所以旧键在加载期就是错误，而且是有用的错误：

```
old.service:2: error: renamed: write Ready=<spawn|exec|notify|exit|pid|none> (this dialect renamed the key; `helmsman-check --migrate` rewrites a unit file)
```

`renamed:` 前缀来自 `src/unit/field.c` 末尾的 `hs_renames[]` 表——它和字段表放在一起，因为一条解释不了的改名就是不存在的改名。`ctl load` 也走同一条路径（错误回复带 message 与 hint），所以运行时与 `helmsman-check` 说的是同一句话。

**迁移是另一半。** `helmsman-check --migrate FILE` 把旧键改写成新键并打印到 stdout：`Type=oneshot` 变 `Ready=exit`（值表在 `src/unit/migrate.c` 里，`oneshot` 不会变成 `spawn`——一次会改掉语义的迁移比拒绝更坏），`After=a b` 变 `Order=after a b`，`ExecStartPre` 变 `RunBefore`。两条它**故意不做**：不碰它不认识的键（未知还是未知，检查器照样会说），也不碰 `[Mount] Type=`——那是文件系统类型，四十年来都叫这个。

**代价是真实的**：这一批之前，仓库里有 139 个集成脚本、约一千处单元文本用的是旧拼写；字段表改名之后它们全部重写，一次 `sed` 加一遍人工复核。这笔账只付一次，付完之后单元文件与状态机说的是同一种话。

这一节的测试在三层：`tests/unit/test-migrate.c` 钉住行级改写（六个值、`Order=` 的方向、`[Mount] Type=` 不动、缓冲区不够就拒绝而不是截断），`tests/integration/migrate.sh` 钉住操作员看到的样子（旧文件被拒且点出 `--migrate`、迁移后的文件真的跑起来、`Stay=yes` 的单元迁移后仍然停在 `started`、`Order=after` 迁移后仍然排序），`tools/mutate-migrate.py` 让"值表改错"与"方向词丢掉"各死一次。

---

## 7. 依赖与调度

| 关系 | 语义 |
|---|---|
| `Gate=` | 硬**启动闸门**：B 起不来则 A 起不来，且 B 先起（隐含排序）。**停 B 不停 A**——systemd 的 `Gate=` 会停，要那个语义写 `Bound=`（§6.4） |
| `Bound=` | `Gate=` 的全部，外加：B 停了 A 也停 |
| `Follow=` | 只有反向停止：B 停 A 也停，但 A 不会因为 B 被启动；不建启动闸门 |
| `Reach=` | 里程碑依赖：A 启动前 B 必须已达到目标状态，但 B 之后失败不牵连 A。自有键，systemd 无对应 |
| `Ask=` | 软依赖：A 请求 B 启动后**立刻继续**（不等那次尝试），B 失败不牵连 A |
| `GatePath=` | 写**路径**不写单元名：解析成 `Gate=`，指向挂载该路径（或其任一级父目录）的 `.mount` |
| `Order=after ` / `Order=before ` | 纯顺序，不建立依赖 |

- 拓扑排序**只认依赖边**，不认"激活边"（socket → service）。
- 环检测在加载期做，含 `before`/`after` 边；报错要指出经过哪条边成环。
- 依赖名非法（空、以 `.` 或 `@` 开头）直接拒绝。
- 环用"正在加载的单元栈"检测，不做无限递归。

### 7.1 落地结论（M2）

- **只有一套拼写，是我们自己的**（§6.6 讲为什么换）：状态机与依赖用本方言的词——`Ready=` / `Stay=` / `Gate=` / `Bound=` / `Follow=` / `Ask=` / `Reach=` / `GatePath=` / `Order=after … before …` / `AtBoot=` / `Run=` / `RunBefore=` / `RunAfter=` / `RunStop=` / `RunStopPost=` / `RunReload=`；与状态机无关的资源键（`Environment=` / `WorkingDirectory=` / `Restart=` / `RestartSec=` / `TimeoutStopSec=` / `StandardOutput=` / `StandardInput=` / `Limit*` / `*Directory=` / socket 与 timer 段）沿用 systemd 的拼写，因为它们描述的是**资源**，不是状态。**不提供别名**：systemd 与 dinit 的旧词不是被接受的拼法，是被拒绝的拼法——`Type=` 报 `renamed: write Ready=`，`helmsman-check --migrate` 负责改写。两套拼写意味着两套文档、两套报错、两套测试，而写错的那一套只会静默变成"未知键"。
- **真正自有的键**明确标注为自有：`Reach=`、`RestartLimit=`、`AtBoot=`、`RunAsConsole=`、`ExportPasswdVars=`、`Ready=none`。它们在 `--fields` 的帮助文本里写明 "Our own key"。
- **图在 `unit/graph.c`**，只认名字与边，不认识服务；Kahn 拓扑 + 环检测，成环时把剩余节点名字拼进诊断。自环直接拒绝。依赖名在**加载期**校验（非空、不以 `.`/`@` 开头、无 `/`），带行号。
- **边方向永远是"from 必须先于 to"**：`Order=before ` 存成反向边；`Gate=` 同时是顺序边与依赖边。
- **oneshot 完成即满足依赖**：oneshot 正常退出后落在 STOPPED，`reason == normal` 视作"已就绪"，不会被依赖方再拉起来一次。没有第五个状态，也没有 `ever_started` 标志。
- **所有启动意图走同一道闸门**：手动 `start`、`.socket` 的连接、`.timer` 的到期、`Restart=` 的再来一次、`start_pending` 的补上、以及闸门自己去拉起一个 `Gate=` 目标，全部落进 `hs_supervisor_start_with_deps()`。底层的 `hs_supervisor_start()` 因此只是"按此刻的依赖结论执行一代进程"，不再是任何外部意图的入口——否则同一个服务会因为"谁叫它起来"而拿到不同的依赖保证，而这种差别只有出问题时才看得见。
- **闸门递归**：拉起一个 `Gate=` 目标本身也过闸门，它的 `Gate=` 同样要满足，否则 A 会架在一个自己都没落地的东西上。递归终止靠环检测（见下条）与 `-EAGAIN` 停靠：目标在等它自己的依赖时，本服务也只置 `waiting_deps`，等 `hs_deps_notify()` 一起唤醒。
- **启动边上的环是加载期结论**：`link_deps()` 末尾用三色 DFS 走一遍硬边与里程碑边，成环时把环上一次边写成 `a -> b` 记一条 ERR，并把环上的服务标 `dep_missing`——它们和"点名了一个不存在的目标"是同一种不可满足，`start` 因此返回 `-HS_EDEPFAILED`、记 `dependency-failed`，递归也就没有下一步可走。
- **oneshot 依赖的排队是"停靠"而非阻塞**：依赖未就绪时服务置 `waiting_deps`，每次状态变化调用 `hs_deps_notify()` 重跑闸门，轮数上限 = 服务数（图无环）。没有 job 队列、没有转换队列。
- **一次通知跑一层，跑完为止**：`hs_deps_notify()` 每轮遍历所有 `waiting_deps` 的单元，闸门放行就启动、返回 `-HS_EDEPFAILED` 就 `mark_failed`、其余算"还在等"；只要有任意一处动了就再来一轮，上限 `count`。`tests/integration/gate-stress.sh` 把这条循环的性质摊开成四格：十二条 `Gate=` + `Order=after ` 的链按序各起一次（重复唤醒会在这里变成两行 `started`）；一个失败的根让八个依赖方全部记 `not started, a requirement failed` 且一个都不跑；十六个等待者共用一个 `AtBoot=false` 的依赖，依赖只起一次、每个等待者只跑一次；`Order=after ` 与 `Gate=` 交错的三个单元在 hold 释放后不重复启动。`tools/mutate-round7.py` 的 `dep-failure-not-propagated` 与 `ordering-hold-ignored` 打的正是这两条边。
- **`Ask=` 也是走闸门，只是不等结果**：`hs_deps_gate()` 对被 `Ask=` 指向的单元调 `hs_supervisor_start_with_deps()`，返回值照样丢掉。绕开闸门（直接 `hs_supervisor_start()`）会让一个自身 `Gate=` 缺失的单元以 `started` 出现，而它下面什么都没有——之后每一条 `Gate=`/`Follow=` 结论都建立在这个假状态上。代价是闸门可以被重入：加载期环检测只覆盖硬边与里程碑，`A Ask= B`、`B Ask= A` 是合法图。所以每条服务带一个 `gating` 位，闸门发现自己已经在被判定时返回 `-EAGAIN`（"上面那一帧正在回答"），环就此收敛；`tests/integration/wants-gate.sh` 两个场景各断言一次——缺依赖的不许起来、互相 `Ask=` 的必须都起来且管理器还在应答。
- **`GatePath=` 是路径的翻译，不是第二种依赖**：`/srv/data/main` 逐级往上试 `srv-data-main.mount`、`srv-data.mount`、`srv.mount`（打开一个路径要走过它的每一级父目录），命中哪个就把它**追加到同一条 `req` 数组**，于是闸门、失败传播、`HS_DEPS_MAX` 上限、去重全都复用 `Gate=` 的那一套，没有第二条路径。单元名用 `hs_unit_name_escape()`——和 `.mount` 文件名是同一个函数，所以 `GatePath=/mnt/my data` 找的就是 `mnt-my%20data.mount`（两份转义会在第一次反查时就分叉，见 §10.5）。**没有单元挂这个路径就跳过**，不报错、不置 `dep_missing`：fstab 没管到的路径很常见，为此拒载整张图是把便利键变成陷阱；相对路径给一条 WARN 后同样跳过（它点在挂载点上没有意义）。`/` 没有单元名，不进链。
- **依赖在同一次调用里失败，就在同一次调用里拒绝**：闸门会替调用方去拉起一个 `Gate=`/`Reach=` 目标，而那次启动可能当场就以 `exec-failed` 结束（可执行文件不存在、`fork` 失败）。目标此时已经躺在终态失败上，不会再有任何事件把它唤醒——要等的那条通知的发送者就是正在等待它的人。所以 `wait_for()` 在启动返回后**重读一次**目标状态，failed 就立刻返回 `-HS_EDEPFAILED`，依赖方记 `dependency-failed` 而不是永久 `waiting_deps`。这条不是"多一次检查"，是没有它就有一个服务会静静地挂在永远不会动的依赖上。
- **缺 `Gate=` 目标**不是加载错误（文件可能只是没装），但服务被标 `dep_missing`，`start` 返回 `-HS_EDEPFAILED` 并记 `dependency-failed`。缺 `Ask=` 只警告。
- **停止边只有一套，就是 `Bound=` / `Follow=`**，存在 `svc->rdep` 里：
  - 显式停 B：先停 B 的停止边对端（子在父之前，递归），再停 B。
  - **B 自己失败也是一次停止**，走同一套边、同一顺序，措辞不同（`%s failed` 而不是 `%s is going down`）。
  - `Gate=` / `Reach=` / `Ask=` **不是停止边**：B 停下或死掉，A 继续跑。`Gate=` 是启动闸门；想要"B 没了我也没"，写 `Bound=`。
  - **重启在途的 B 不算停下**：退出后重启决策为"再来一次"时（`Restart=` 且未超限，含 `RestartSec=` 延迟窗）不传播，否则每一次崩溃重启都会把整棵子树拆掉，而且拆完不再回来。
  - 依赖失败被标 `dep_failed` 的服务自己也没起来，但它的停止边照样传播：一个"整体"没起来，它的"部分"没有存在的理由。
- **没有 `target_state`，只有四个优先级**（见 §7.2）。
- **`--once`**：启动全部 `AtBoot=` 后，等所有服务进入 started/stopped 且无等待即退出，用于开发与集成测试。它与 `quit_when_idle` 的区别是"启动完成"而不是"全部停止"。
- **"静止"包含还没回收的 `RunBefore=` 子进程**：`hs_supervisor_idle()` / `hs_supervisor_settled()` 除了 pid、`RunStop=` 子进程、重启定时器与 `waiting_deps`，也看 `pre_pid`。状态可以先回到 `Stopped`，进程不行：把"状态已停"当成"我的子进程都没了"会让管理器在自己的孩子还活着的时候退出。

### 7.2 为什么没有 `target_state`，以及优先级

dinit 区分当前状态与目标状态，每次状态变化后问一句"现在和目标一致吗"，不一致就朝目标再走一步。我们没有那个字段，取而代之的是四个明确的优先级——**每一个都只依赖局部信息**，所以不需要一个全局期望值来仲裁：

1. **显式停止最硬**：`stop` 请求立即生效，清掉 `start_pending`，并让停止传播继续。谁想启动都得等它停完。
2. **显式启动排在停止之后**：服务在 `STOPPING` 时收到 `start`，不打断停止，只置 `start_pending`，调用方拿到 `-EBUSY`（请求记住了，不是拒绝了）；停完立刻启动。停止中途打断会让 `RunStop=` 和下一代进程同处一个停止事务里，`RunStop=` 也就会对着一个它没见过的 pid 收尾。`test-restart` 的 `start_while_stopping_queues` 钉住这条：停止中 `start` 返回 `-EBUSY`、状态仍是 `STOPPING`、pid 没换，停止走完之后新的一代起来、`start_pending` 归零。
3. **依赖释放与失败传播**：由停止边（`Bound=` / `Follow=`）驱动，见 §7。它在"没有显式请求"时才起作用。
4. **重启策略最后**：`Restart=` 只在停止不是显式请求、也没有人排队启动时生效。判据是停止原因而不是"谁调的"：`hs_state_restart_decision()` 见到 `HS_STOP_TERMREQUEST`（我们请它停、它停了）直接返回"不重启"，与 systemd 的 `forbid_restart` 同一条规则。没有这条，`Restart=always` 会把一次 `stop` 变成 `RestartSec` 之后的一次 `restart`——服务停不下来，`--once` 永远不 settle。排队启动优先于重启延迟：`start_pending` 在 `after_stop()` 里先于 `RestartSec` 被消费，且只消费一次（残留的标志会让 `hs_supervisor_settled()` 永远为假）。`test-restart` 钉住这四条交界：三条并发 `start` 只产生一个后继（单位在启动时追加一行，最后数行数）、`start` 取消已武装的重启定时器、`start_pending` 不受 `RestartSec=5000` 影响、显式 `stop` 之后 `settled` 为真。

这不是五个状态，也不是一个总会和事实走散的目标字段：状态机仍然是四态 + 派生 `failed`，期望值分散在"这次请求是谁发的"里。等 socket/timer 激活落地，需要仲裁的只有"多个激活源同时要求启动"——那时要加的是激活源的优先级，而不是 `target_state`。

### 7.3 失败传播：`Conflicts=` / `OnFailure=` / `OnSuccess=`

前面那一整套依赖回答的是"谁能起来"，这三个键回答的是另外两件事，都不进 `hs_deps_gate()`：

| 键 | 语义 | 生效时机 |
|---|---|---|
| `Conflicts=` | 两个单元不许同时在线，**双向**：谁后起来谁把对方按下去，并等到对方真的下去 | 启动前，闸门之前；启动等对方停完 |
| `OnFailure=` | 这一代以失败结束时，拉起点名者 | 重启策略判定"不再回来"之后 |
| `OnSuccess=` | 这一代以非失败结束时，拉起点名者 | 同上 |
| `Chain-to=` | 这一代结束（成败都算）时接续点名者，见 §7.4 | 同上 |

**`Conflicts=` 在闸门之前读。** "这两样不能同时在机器上"是关于机器的事实，不是本单元要满足的某个条件：如果冲突方还开着，无论闸门的结论是什么、要等多久，它都得先下去。放在闸门之后就等于"依赖满足得慢的时候两个冲突单元可以共存一会儿"，而那一会儿正好是有人在用它们的文件系统的时候。被按下去的对方走普通停止，所以它自己的停止边照常传播——和一次请求产生的级联是同一条路。

**两个方向都要登记。** `link_conflicts()` 写两份：`x` 声明 `Conflicts=y`，`y` 的 `con` 数组里也出现 `x`，因为"不许共存"这句话从哪边读都一样。少写一份的后果是单向的：先起 `y` 再起 `x` 会按下去，反过来不会，而写配置文件的人以为自己写的是对称的。两个单元都没声明时没有边——不做一个全局"两两比较"的O(n²)扫描。

**"不许共存"承诺的是窗口，不是状态。** `stopping` 也是一个进程还活着的状态：发出 SIGTERM 就返回，两个单元会一起活到对方真的停完——`TimeoutStopSec=` 默认 10 秒，`RunStop=` 再长一点，这个窗口可以以分钟计，而它正好是有人在用同一份文件的时候。所以冲突方还开着时，`start` 不只按下去，还**等**：置 `waiting_conflicts`、返回 `-EAGAIN`（调用方看到 `waiting for conflicts`，和依赖等待是同一类"请求记住了"），对方停完的那一刻由 `hs_conflicts_wake()` 经 `hs_supervisor_start_with_deps()` 把全部闸门重新过一遍——第二个冲突、还没起来的依赖，都在这条路上重新回答，而不是在唤醒处再写一份规则。停机中的冲突方不去再发一次 stop：会重置它的停止预算，而它已经在路上。

**等待可以被取消。** 排在队里的启动在 `stop` 到达时清掉 `waiting_conflicts`（`hs_supervisor_stop()` 里与 `start_pending` 同行），否则"对方停完就拉起"会把一个刚被叫停的单元拉起来。关机同样清掉：关机结束等待，不等待冲突。

**代价：`start` 不再同步回答"起来了"。** 与"停止中 `start` 返回 `-EBUSY`"同一条约定——请求被记住，不是被拒绝；socket 激活与触发器走同一个 `hs_supervisor_start_with_deps()`，因此自动获得这条规则。

**这一格是真抓到 bug 的。** `e3d97da` 的实现只停不等：`b` 停在 `stopping`（`trap "" TERM`，`TimeoutStopSec=3`）时起 `a`，`a.started` 与 `b` 的 pid 同时活着，窗口长到超时用完为止，日志里也没有"conflicts ... stopping it"——`stop_conflicts()` 对 `STOPPING` 直接 `continue`。`tests/integration/conflict.sh` 的第一格就是这么红的；修法是把"按下去"与"等"合成一件事。

**自我引用与尚未加载的名字只记 DEBUG 级。** 依赖链接在**每次 load 之后**重建（新载入的单元可能正是别处点名的那个），所以"此刻找不到"通常是"还没轮到它"，写 WARN 会让每次启动刷一片假警。真正需要说的是运行时的那一句，而它说的是结果：一个点名了 `OnFailure=` 却一份都解析不出来的单元，在它自己失败时**照常失败**，没有第二句话可补——那种情况仍然是 `status` 能看见的事实（列表为空），不是一条被吞掉的日志。

**`OnFailure=` / `OnSuccess=` 只在"不再回来"之后。** 位置在 `hs_service_after_stop()` 的尾部，`hs_state_restart_decision()` 与 `start_pending` 都消费完之后。`Restart=always` 的服务崩溃一次会被拉回来，那一次崩溃不是这个键意义上的失败——它没结束，它在重启。反过来说，任何"先扇出再重启"的顺序都会让 `OnFailure=` 变成一条重启计数器，把下次崩溃之前发生的事情提前通知一遍。

**请求的 stop 不触发。** `stop` 是人的决定，不是服务的失败，哪怕它带着 `SIGTERM` 的退出码结束（`status` 里照样写 `failed`，那是记录停止原因的地方，不是触发器读的地方）。没有这条，一次 `systemctl stop x` 就会让 `OnFailure=` 的救援单元起来，而关机时每个单元都会来一次——`OnFailure=` 于是变成"每次关机都跑一遍"。

**关机期不触发。** `sup->shutting_down` 期间不扇出：正在关机的机器上拉起新东西，只会在级联停止里多一个要收的进程。

**触发器启动的单元不再扇出自己——这是本仓库的刻意偏离。** systemd 允许 `A OnFailure=B`、`B OnFailure=A` 成环；我们不允许，理由不是"系统更喜欢安静"，而是**本管理器没有启动限速**：`A` 失败 → `B` 起 → `B` 失败 → `A` 起 是一个零延迟的 fork 环，`--once` 永远不 settle，日志以飞行速度增长。所以每个服务带一个 `triggered` 位：由触发器拉起的那一代**读一次即清零**，它的结束不再扇出。代价是"B 的失败不会触发 C"，那句话写不出配置文件——这是文档里的代价，不是沉默。

**触发器启动的是"一次启动请求"，不是"把状态改成 STARTED"。** 位置在 `after_stop()` 尾部，走的是 `hs_supervisor_start_with_deps()`，与客户端 `start` 和 socket 激活同一个入口——所以目标在停机中时要排队（`-EBUSY` + `start_pending`），与别人冲突时要等窗口，依赖没上来时要过闸门。直接调 `hs_supervisor_start()` 会让救援单元落到一个还没停完的进程上，`tests/integration/trigger-cascade.sh` 的第一格就是这个（`trigger-target-skips-the-gate` 变异把它红出来）。

**`triggered` 位属于"真的跑起来了的那一代"。** 它在读到点名时置位、在该代结束时读一次清零，所以由触发器拉起的一代不再扇出自己。但如果这次启动在中途被收回——冲突排队时来了 `stop`，或者停止中排队时被取消——目标根本没跑过，这个位就不能留下：留下它等于替目标记了一笔"我是被拉起来的"，而它的下一次真实失败会因此静默不扇出。清除点在 `hs_supervisor_stop()`，与 `start_pending` / `waiting_deps` / `waiting_conflicts` 同一处（`cancelled-trigger-keeps-its-bit` 变异钉住）。这一条是 `e3d97da` 里的真缺陷，只是要"触发 → 排队 → 取消 → 再失败"四步才看得见。

**`OnFailure=` 不改变本单元的结论。** 它不参与 `hs_state_apply()`，失败后的记录、退出原因、`status` 的输出都不变；被拉起的单元自己起不来也只是它自己的一条 `start-failed`。触发器是通知，不是第二个依赖系统。

`tests/integration/trigger.sh` 五格：失败扇出、干净退出扇出、请求的停止不扇出、触发器启动的不再扇出、冲突双向且不共存。第三格与第四格各踩过一个坑，两个都不在代码里：**停一个从未启动过的单元是空操作**，那一格原本"什么都没触发"，所以对任何一个实现都是绿的；**点名一个已经在跑的单元会掩盖触发**，因为下游会跳过"启动一个已启动的单元"，所以那一格换成了一个没被别处点名的目标，两个列表都点名（被杀死的请求性停止在记录里是 `failed`，只写 `OnSuccess=` 是在问错的列表）。`tools/mutate-trigger.py` 五条变异全部被抓：`onfailure-ignored`、`onfailure-fires-on-requested-stop`、`triggered-fires-its-own`、`conflicts-one-way`、`conflicts-not-waited-for`——第一条变异的活口正是第三格那个空操作，改完才堵上。冲突的窗口另有一套：`tests/integration/conflict.sh` 八格（停止窗口、STARTED 也要等、排队不被丢弃、取消的排队不起、三冲突等最后一个、等待是按单元的、冲突在闸门之前但不替代闸门、关机结束等待），`tools/mutate-conflict.py` 四条（`stopping-is-not-a-window`、`wait-not-recorded`、`wake-skips-the-gate`、`wake-on-any-stop`）全部被抓。触发器一侧还有 `tests/integration/trigger-cascade.sh` 四格（停机中的目标排队、已失败的目标被重新拉起、两个名字两次启动、取消的触发启动不留痕，后者踩到的正是上面那条 `triggered` 残留），`tools/mutate-trigger.py` 因此从五条涨到七条（新增 `trigger-target-skips-the-gate`、`cancelled-trigger-keeps-its-bit`），7/7 被抓，两个脚本任一红即算抓住。

### 7.4 接续：`Chain-to=`（dinit 的形状）

dinit 的 `chain-to`：一个键、一条边、两个判决。**这一代结束就启动点名者**，成功结束算，失败结束也算。systemd 要写 `OnSuccess=` 加 `OnFailure=` 两行才有同样的意思，而两行意味着两个判决可以分裂——一半的接续会在没人注意的时候只做一半。`Chain-to=` 没有这个可能：它只问"结束了没有"。

**生效点与触发器同一处，三条守卫同规则。** 在 `hs_service_after_stop()` 的 `fire_triggers()` 里，重启策略判定"不再回来"之后：请求的 `stop` 不接续、关机期不接续、被接续拉起来的那一代不接续自己（同一个 `triggered` 位，读一次即清零）。

**与 dinit 的分歧，写明白。** dinit 里手动 `stop` 也会沿着链走下去——链是配置的一部分，人不该因为按了一次停止就把它剪断。我们不这么认为：人按下停止之后又冒出一个进程，是这台机器上最难解释的一类行为，而上面 §7.3 的 `OnFailure=` 已经为同一条理由做过同样的选择。要对一个不接续的停止做"接着来一个"，写 `OnSuccess=` 或让控制端自己 `start`。

**链只走一跳。** `A Chain-to=B`、`B Chain-to=C` 在 B 由链拉起时不会走到 C。原因与 §7.3 拒绝触发器成环是同一个：本管理器没有启动限速，任何"运行时再扇一下"的规则在成环时都是一个零延迟的 fork 环。代价是一串接力写不出来。**要真串链，替代品是加载期的环检测**——所以真正的环在加载期就被拒了，运行期那一跳只是不让配置里那句"接续"变成一句空话。

**目标已经在跑就是 no-op。** `STARTED` 或 `STARTING` 时不二次启动、也不打那条日志。启动一个已启动的单元本来就会被下游跳过，但日志会留下一条"接续了"，让事后读日志的人以为多了一次启动。

**加载期两次拒绝。** 自环：`service %s: Chain-to= names itself`（ERR），丢这条边。环：`chain cycle: %s: Chain-to= %s closes it, refused`（ERR），**并切掉环上的每一条边**，不是只切闭合的那一条。只切一条的话"切哪条"取决于哪个单元先被走到：同一份配置在一台机器上走一跳、另一台上一步都不走，是两种行为共用一个配置文件。整环切断不依赖顺序——要么都不动，要么都不走；环外面那条指进来的边（要是有人从外面指进来）当然留着，它不是环的一部分。

**"回到起点"不是环的定义。** 第一版从每个单元出发走一遍链、看会不会走回它自己，这对 `x→y→x` 成立，对 `a→b→c→b` 不成立：那条链永远回不到 `a`，看起来是一条干净的链，环在中间。而 `a→b→c→b` 正是有人在一条能用的两条接续上加一行就会写出来的形状。所以现在是每个单元一对龟兔（走一步与走两步，相遇即在环上），再从环外那段尾巴走回来找到入口——入口是环上的点，报错就报这一句：入口自己是谁、谁的手接回它。

**一条坏配置只说一句。** 依赖链接在每个单元加载后各跑一次，一个坏文件会被 11 个单元各看见一次；所以两类错误各带一个一次性标记（`chain_self_reported` / `chain_cycle_reported`），干净加载后复位，下次坏掉再报。两个标记分开是实测踩出来的：合并成一个时，自环那条先报到就把同一趟链接里发现的环吞掉——报错去重把另一种错误也去重了。

**代码落点。** `src/service/chain.c`：`hs_supervisor_resolve_chains()` 把 `Chain-to=` 解析成 `svc->chain`，自环/环在这里拒绝；由 `link_deps()` 在 `link_conflicts()` 之后调用——链图与依赖图是两张图，链不参与闸门，晚一步不影响任何启动顺序。这个文件是被 700 行门禁逼出来的（`deps.c` 加完就过线），顺手把 `unit_name_eq` / `find_service` 提升成公共的 `hs_unit_name_eq()` / `hs_service_find_by_name()`，免得链图复制一份后缀归一逻辑然后与依赖图漂移。

**测试。** `tests/integration/chain.sh` 七格：①干净结束接续 ②失败同样接续（一个键两个判决）③请求的停止不接续 ④目标已在跑时 no-op ⑤环被拒且不转 ⑥自环被拒 ⑦尾巴接进环（`a→b→c→b`）也被拒，且 `a` 那条不在环上的边要留着。第④格断言的是"**没有**那条日志"而不是日志行数——`simple` 单元不打 `starting` 行，数行数会数出一个假的绿。第⑤⑦格用 `Run` 往文件里追加行来数接续次数，不数日志。第⑤格把环上两个单元**各自手动启动一次**：只启动一个的话，"切了一条边"的实现在某种加载顺序下也全绿，那种绿是运气。第⑦格另加一条"`a` 的接续日志出现过"——它证明切的只是环，不是视野里所有的链。

`tools/mutate-chain.py` 八条变异全部被抓：`chain-ignored`、`chain-only-on-success`、`chain-fires-on-requested-stop`、`chain-restarts-a-unit-that-is-up`、`chain-cycle-allowed`（不切）、`chain-ring-cut-one-edge-only`（只切闭合那条）、`chain-hare-moves-one-step`（龟兔同速，等于"任何链都是环"）、`chain-self-allowed`。

**这八条第一次跑时全部"被抓"，但什么都没证明。** 刚加完一次性标记那会儿 `chain.sh` 在**未变异**的树上也是红的（自环那条先报到、把环那条吞了），于是每条变异都红在同一个断言上——"6/6 caught"在这种形态下与"0 条变异"等价。变异脚本最后那句 `the unmutated suite is red` 就是为这种情况写的：它比每一条 caught 都值得看。标记拆成两个之后，才轮到每条变异红在自己的格子上。

---

### 7.5 加载模型：一个名字值得一次文件读（dinit 的答案）

dinit 对"这个服务在哪"的回答不是"我早读过了"，而是"现在去读"。systemd 的答案是相反的：`daemon-reload` 把整棵目录树清点一遍、建成内存里的图，之后所有引用都只查这张图。两种答案在"管理器启动之后有人往单元目录里放了一个文件"这件事上分叉——systemd 那边它不存在，dinit 那边它就是存在。

**我们保留启动时的全量扫描，但补上"引用即读"。** `list`、`status`、`AtBoot=` 的语义都建立在"知道盘上有什么"上，把它换成"只知道读过的"要改的是三件事（清点、`list` 的答案、`AtBoot=` 的枚举），那不是加载模型的问题，是另一个决定，单独做。这一节落地的只是：**一个名字被点名时，如果它还没加载，就去盘上找它、读它**，落点是 `hs_supervisor_pull_in()`，因为那是唯一知道单元目录的地方。

四个入口：`hs_supervisor_load_dirs()` / `hs_supervisor_reload_dirs()` 在扫描之后、`apply_wants_links()` 之前跑一次闭包；`ctl start <name>` 找不到单元时先读一次再报 "no such unit"；`ctl load <file>` 读进来的文件可能点名管理器从没见过的邻居，所以它也补一次闭包。

**闭包是有轮次的，一轮一个快照。** `hs_supervisor_pull_in_refs()` 最多 16 轮（`HS_PULL_IN_ROUNDS`），每轮只遍历"本轮开始时已存在"的单位——这一轮新读进来的那些，下一轮才有自己的机会。这样 `head→mid→tail` 一条链一轮走一步，而不是在同一次遍历里边走边长、把遍历器和被遍历的数组改到一块儿去。16 轮是终止条件的上限，不是配额的算法：真到 16 轮还不收敛，说明有一串比 16 更长的名字接力，那一串会被静默截断——代价写在明处，好过让一个自我命名的配置把加载期变成死循环。

**引用面覆盖全部九种点名**：`requires` / `binds_to` / `part_of` / `wants` / `conflicts` / `on_failure` / `on_success` / `after` / `before`。`after=` 与 `before=` 也读，因为一条顺序边指向一个不存在的单元，与该单元被拼错是同一件事的两面，而这一版没法区分——读一次之后，"不在盘上"才是真的不在。

**模板也在闭包里，和"单元"同一级。** `foo@.service` 的 `Gate=` / `Order=after ` 说的是每一个将来的实例，而实例是在 accept 时才克隆出来的——socket 启动的那一刻，实例还不存在，这一趟闭包是模板的引用还能被读到、而不用等一个连接来触发它的最后时刻。只走服务表的那一版会让 `worker@.service` 的依赖停在盘上：socket 起得来，实例也起得来，只是它的 `Gate=` 在克隆之后被判成"没有定义"。这个洞在其他任何测试里都看不见，因为把 `database.service` 放进目录、开机扫一遍就已经加载了——**要让这个缺陷显形，依赖的目标必须在扫描之后才出现在盘上**（`tests/integration/template-deps.sh` 的第 1 格就是这样摆的：先起管理器，再写文件，再 `ctl start worker.socket`）。实现上 `pull_in_cfg()` 收的是一份配置而不是一个服务，服务表与模板表各走一遍。

**mask 比名字更权威。** 被引用的名字若解析到 `/dev/null` 软链，`pull_in()` 打一条 NOTICE `masked, not read by name` 然后返回 NULL，不加载。理由与 §7.3 拒绝触发器成环同源：**人能关掉的东西，配置里的一行字不能自己打开**。这条 NOTICE 同时是判据——掩码文件是空的，空文件与坏文件在"没加载"上收敛到同一个答案，只有那句 NOTICE 能说出是哪一个在说话；测试因此既要求这句在，也要求 `rejected while being loaded by name` **不在**（把 mask 当成一个坏文件是另一种错，两种错刚好都长着"没加载"的脸）。

**`.wants/` 链接不做 pull-in。** 那条分支写了又删了，不是懒得测：链接本身就是盘上的一个名字，全量扫描已经把链接目录走过了，目标只可能"已在"或"不在盘上"；前者情形下 pull-in 不可达，后者情形下 `Ask=` 是软依赖，一条指向空处的愿望本来就该安静地不成立。管理器跑起来之后新出现的链接归 `reload` 管，那是另一条命令该回答的问题。

**加载期不连边，一次成图。** 扫描是一个文件一个文件读进来的，`hs_supervisor_load_file()` 每读成一 个就把边重算一遍——这在一张读到一半的表上等于给"还没轮到的人"判"不存在"：`x requires y` 而 y 只是排在列表后面，日志里就多一句 `requires y, which is not defined`，两千微秒后再被下一遍连边悄悄推翻。`struct hs_supervisor.loading` 把这两件事分开：扫描期间只加载（`load_dirs()` / `reload_dirs()` 各置一次，含闭包与 `Ask=` 软链），扫描结束清位、连一次边、再 `hs_deps_notify()`。运行时 `ctl load` / `ctl start` 不置位，仍旧一次加载一次连边，因为那里读进来的确实是"从没见过"的名字。判据在 `tests/integration/deps-stress.sh` 第 1 格：四个单元全在盘上时，日志里不许出现 `which is not defined`。

**`hs_deps_notify()` 的两份工作。** 它现在同时是"依赖等到齐"和"排序等到齐"的唤醒点，反复重扫等待中的单元直到某一趟没有推进。错的形状只有三种：启动两次、漏唤醒、把还能救的判死。`tests/integration/deps-stress.sh` 四格全部从单元内部断言（每个单元往同一个文件里写一次自己的名字，于是"启动了两次"是行数而不是一次采样）：①四层，`Order=after ` 与 `Gate=` 交错，marker 里的相对顺序就是顺序；②启动期就失败的依赖（`RunBefore=/bin/false`，不是"起来之后再死"——那是另一个问题）连带上层全部 `failed`，且两个上层一次都没跑；③十二个等待者排同一个依赖，依赖只 `started` 一次、每个等待者恰好一次、且都在它之后；④`Gate=` 没有 `Order=after ` 时，依赖已失败仍允许启动——`Gate=` 是要求，不是顺序，这一条钉住它，改它就得先改测试。

**测试与变异。** `tests/integration/pull-in.sh` 五格，全部在"启动时目录是空的、文件后放进去"的形态下测，因为那是"在盘上但没加载"唯一能存在的形状：①`ctl load` 一个别处的文件，把它 `Gate=` 的邻居从目录里读起来，且顺序是 dep 在前；②`ctl start` 直接按名字读一个 boot 之后才出现的文件；③三段链一次闭包全读出，且 `tail` 最先跑；④被 mask 的单元不被引用反激活，依赖它的单元启动失败且日志点名，mask 那条 NOTICE 在场、`rejected` 不在场；⑤既不在盘上也没加载的名字仍然是 "no such unit"（加载器不从字符串里造单元）。`tools/mutate-pull-in.py` 四条：`pull-in-never-reads`、`pull-in-ignores-the-mask`、`pull-in-one-round-only`、`start-does-not-pull-in`，四条全部被抓；`ci.yml` 的变异作业里同一步跑它们。`tests/integration/template-deps.sh` 三格管模板：依赖在扫描后才落盘，闭包必须按名字把它读起来；一个连接之后 database 先于实例运行；两个 `started` 各一次。`tests/integration/template-storm.sh` 两格量的是同一件事在并发下的形状——八个连接同时要同一个还没加载的依赖，它只被读一次、只被 `started` 一次、且排在任何实例之前；第二个连接要一个永远不会出现的依赖时，每个实例各得一条 `requires X, which is not defined`，监听器和管理器都活着。`tools/mutate-round7.py` 的 `template-refs-not-walked` 打的就是这个洞，判据是两个脚本的**与**（`template-deps.sh+template-storm.sh`）：只跑前者时变异体在它那一格就已经红，风暴那格单独也红（把模板表那行改成 `grew += 0` 后八条日志各说一次 `db.service` 没定义）。

---

## 8. 激活

四条路，一个出口。全部汇入 `trigger → 检查依赖 → 启动 → 等就绪 → 广播状态`。

1. **Socket 激活**（被动）：监听 fd 可读 → 启动对应 service，fd 以 `$LISTEN_FDS` 形式传下去
2. **Timer 激活**（被动）：单调时钟（不受系统时间修改影响）与真实时间两种
3. **显式请求**（主动）：控制面 `activate <unit>`，可等待就绪也可立即返回
4. **RT 信号**（最后手段）：沿用 systemd 的编号——`+3` halt、`+4` poweroff、`+5` reboot（走正常停机），`+13` / `+14` / `+15` 同样的三件事但不问服务（见 §11.5）

第 4 条是控制面不可用时的唯一入口，实现成本几乎为零（signalfd 已在）。编号不自己发明：会用 `systemctl halt/poweroff/reboot` 那套工具的人，也会 `kill -RTMIN+14 1`。

**死锁防护**：显式请求激活带调用链标识，同一链条上出现环即拒绝，不挂起等超时。

**D-Bus 预留**（不实现）：`trigger` 抽象里留第三种来源；字段表登记 `BusName=` / `Ready=dbus` 标为未实现，解析器认、检查器明确报"当前版本未支持"，避免静默忽略。

---

### 8.0 落地的触发源（现状）

已经能触发的：控制面 `start`/`restart`、`enable` 生成的 `Ask=` 边、开机扫描时 `AtBoot=yes` 的单元（第 3 条），socket 单元上的可读事件与 timer 单元的到期（第 1、2 条）。RT 信号入口（第 4 条）还没有代码。`WantedBy=` 的消费在 §5.4。

`Ask=` 也走这条路，不是旁路：它和显式请求共用 `hs_supervisor_start_with_deps()`。`Ask=` 是软边，加载期的环检测只覆盖硬边与里程碑，所以 `A Ask= B` 配 `B Ask= A` 会无限递归——`hs_deps_gate()` 因此带一个 `gating` 位，发现自己已经在被判定中时返回 `-EAGAIN`。ARM 上少这一位会撞穿线程栈，而不是报一个错。

### 8.1 socket 激活失败：退避，然后放手

监听 fd 上来了连接、目标服务却 `EXECFAILED`（Run 不存在、路径不可执行）时，fd 仍然可读，于是每一次唤醒都会再拉起一次——审计里实测 **50ms 内 337 轮**，全是 fork/exec 失败。fd 不能丢（连接还在），只能限制"多久再试一次"。

策略单独成模块 `src/service/socket-activate.c`：首次 `100ms`，每次翻倍，封顶 `5s`，第 `6` 次失败后放弃并在日志里留**一条** ERROR，之后这个监听不再自动拉起服务——连接留着，人可以 `helmsmanctl start` 手动再试。

**判据是"有没有创建出一个进程"，不是某个词。** `EXECFAILED` 和 `STARTFAILED` 都走退避：前者是 `fork`/`exec` 失败，后者是 `RuntimeDirectory=` 建不出来、socket 的 `bind(2)` 被拒、`mount(2)` 拒绝挂载——两者都没有进程被创建，连接都没人拿走，fd 仍然可读，立刻重新武装就是同一个 fork 环。进程起来了、自己退出（`Restart=` 该管这件事）才立刻清零重新武装：那一类失败的恢复方式是快的，这一类需要人。

这个判据曾经写成 `svc->rt.reason == HS_STOP_EXECFAILED`，`start-failed` 落地后它没跟着改，于是 `.socket` 指向一个 `RuntimeDirectory=` 建不出来的服务时**每秒重新激活约 12.9 万次**——比 §8.1 开头那个 337 轮/50ms 还差两个数量级，而 CI 全绿，因为当时唯一的用例用的是"可执行文件不存在"，恰好还是 `EXECFAILED`。教训不是"漏了一个 `||`"，是**加一个 reason 等于给每个读它的判据加一条"要不要认"**：`-Werror=switch` 能逼所有 `switch` 认识新枚举，但 `if (reason == X)` 不在它的管辖范围内，而恰恰是这种判断决定了一次失败要不要进退避。往后加 reason 时，`grep -n "HS_STOP_" src/` 里每一处比较都要重新回答一次。

`tests/integration/socket-exec-failure.sh` 盯三件事：1.2 秒内尝试次数落在 2–8（既退避了、也没退到像坏了），放弃只报一条，放弃后不再尝试，且管理器仍在应答。`tests/integration/socket-start-failure.sh` 是同一个判据的另一半：程序是好的（`/bin/true`），挡住它的是 `mkdir` 的 `EACCES`（`--runtime-dir=` 指向一个不可写的目录）。它**不数日志行**——没到进程的失败没有 `exec failed` 可数——它等"放弃"那一行：旧行为每轮把计数清零，那一行永远不出现，所以等待本身就是断言；另外还要求从连接到放弃至少过了 1 秒（不是一口气冲过去的），以及 `status` 说的是 `start-failed`。

---

## 9. 控制协议

### 9.1 控制面（客户端 → 管理器）

- 一条 Unix domain socket，一行一条文本命令，请求-应答
- 首行版本握手，然后按双方都支持的最低版本对话
- 命令：`start` / `stop` / `restart` / `status` / `list` / `load` / `unload` / `reload` / `enable` / `disable` / `mask` / `unmask` / `catlog` / `setenv` / `signal` / `shutdown` / `subscribe`
- **异步**：每条命令带请求 id，立即回 `ACCEPTED <id>`，完成时回 `DONE <id> <result>` 或 `FAILED <id> <reason>`。加 `--wait` 时客户端等自己的 id，用户感受仍是同步
- 可取消：`cancel <id>`（§9.1.1）；每个请求带超时，超时由管理器清理，不依赖客户端存活
- 权限：socket 文件权限 + 可选 `group=`，不引 polkit

**job 有身份，但没有自己的状态机。** 每个服务只有一个目标状态，重复请求只是再次设置同一个目标：已在运行时回"已在运行"，正在启动时回"正在启动"。而"管理器还欠谁一个答复"是另一件事，也是 `list-jobs` 打印的那张表：一个 job 在收命令时拿到号码，**寿命属于管理器而不是连接**——客户端断了，job 继续跑；操作结束时它写一行结局（`job 17 start data.service result=ok age=120ms`），有人听就再答一次。**先占座，再动手**：槽位在操作之前拿到，不在之后补登记。表满时请求必须被拒绝，而一个背后还跑着操作、嘴里说"没地方"的拒绝不是拒绝——它没有任何人看得见的记录，`list-jobs` 少一行、结局行少一行，操作本身却可能已经挂上去了。所以拿不到槽位就什么都不做；拿到了、操作却在调用里同步结束，则由命令自己答（`handed` 之前，settle 回调不许碰这个 job），否则回调先答一次、命令再答一次，客户端会收到两个不同的结局。容量有三条边界，都不许隐式：job 表 32、连接 8、helper 子进程 8——所以"表满"只能由**排队中的启动**和**没人听的 job** 堆出来（`job-capacity.sh` 就是这么堆的）。这**不是** job 状态机：`phase` 仍从"请求走到哪一步 + 单元当前状态"读出来，所以不存在"job 说 running、单元说 stopped"这种要仲裁的组合。

### 9.1.1 落地结论（M3 第一块）

- **线路格式**：`HELMSMAN <版本>` 握手 → `OK <版本>`；命令 `<id> <verb> [arg [rest]]`（id 可省，省时为 0）；应答 `DONE <id> <payload>` / `FAILED <id> <reason>`，以及长应答用的 `DATA <id> <chunk>`。一行一条，payload 里没有换行，客户端按行读即可。
- **命令全部同步应答，事件才是异步的**：命令回 `DONE` 时结果已确定，`catlog` 虽然分多行回，也仍在一次应答里；真正长在时间上的只有 `subscribe`——它先回 `DONE subscribed`，之后同一连接上陆续收到 `EVENT` 行（§9.1.4）。不做 `ACCEPTED`：立刻能给出结果的命令再套一层"已接受"，只是把一次交换变成两次。
- **`status` 的单元名是可选的，省掉问的是整台机器**：`running|degraded|maintenance units=N started=M failed=K boot=<ok|S5.1|dev>`。三个词都是**算出来的**，不是存下来的：早启动没跑完（`boot=` 给出停在哪一阶段）是 `maintenance`——一台没有 `/proc` 的机器是在修，不是在跑；早启动正常但有单元停着且原因算失败是 `degraded`；其余是 `running`。`boot=dev` 指这次运行根本没走早启动（开发模式），它不参与上面的判断。计数每次现算（`hs_supervisor_counts()`），所以没有第二份真相会和状态机走散。
- **`SIGHUP` 与控制面的 `reload` 是同一件事**：一个实现（`hs_supervisor_reload_dirs()`），两个入口——控制 socket 与"没有客户端在场时也能按一下"的控制台/终端。用 `--unit=` 按路径给的单元没有目录可重扫，`SIGHUP` 就明说这一点，不假装加载了什么。
- **`<id>` 现在就存在**：客户端不必解析自己的 id 回来，格式已经定型，加异步时不用改协议。
- **命令集（本期）**：`list` / `list-jobs` / `list-done [n]` / `cancel <id>` / `list-sockets` / `status [unit]` / `start` / `stop` / `restart` / `signal <unit> <sig>` / `setenv <NAME=VALUE>` / `unsetenv <NAME>` / `env` / `load <path>` / `unload <unit>` / `reload` / `enable <unit>` / `disable <unit>` / `mask <unit>` / `unmask <unit>` / `catlog <unit> [bytes]` / `shutdown` / `version`。单元名可带可不带 `.service`。
- **`list-sockets` 一个地址一行，走 `DATA` 流**：`<address> <unit> <service> <mode> <owner> <state>`，制表符分隔（客户端把 `DATA` 原样写到 stdout，所以分隔符得是看得见又不冲突的那个）；`DONE` 只回摘要 `<N> address(es)`，且因为这一路是流，摘要落到 stderr。不进一行 `DONE` 的理由是尺寸：一个单元最多 8 个地址、每个 64 字符，加上单元名与属主早已超过 `HS_CTL_LINE_MAX`(512)，而"截断一半的监听表"比不给更糟。地址列打的是**配置**（`ListenStream=`/`ListenDatagram=` 的原文），不是 `listen[]` 里绑定后的副本——这样 bind 失败、或者单元停着，运维仍能看到"它本来想听哪里"，这正是排查时最需要的对照。`<service>` 就是 `Service=` 或同名推断（`hs_socket_target_name()`），`<mode>` 是八进制，`<owner>` 是 `user:group`，缺省 `-:-`。
- **`catlog` 的上限是一个环**：不给字节数时给 4096（够看一次崩溃），给了就按给的给，最多 32768（一个 32 KiB 的捕获环）——要更多不是错误，只是没有更多。应答边走边冲刷，所以 32 KiB 二进制（转义后 ~128 KiB）不需要一次性进队列。
- **`DATA` 是长应答的分块**：`catlog` 的字节按 96 字节一块发出，每块一行 `DATA <id> <chunk>`，块内转义（`\\`、`\n`、`\r`、其余非可打印用一个 `\xNN`），最后仍以 `DONE <id> "<N> bytes, <M> dropped"` 收尾。转义让任意字节（包括二进制输出）都能塞进"一行一条"的格式，而不需要第二条线路、也不需要 base64。客户端看到 `DATA` 就说明这是一条流，收尾摘要打到 stderr，stdout 只留真正的日志字节。空日志也发一条空 `DATA`：客户端因此不必靠"有没有 `DATA`"猜命令类型。
- **`reload` 只重读目录，不改运行中的服务**：扫 `--unit-dir`（以及 `/etc` + `/usr/lib` 的两层）→ 新文件登记（`N new`）、磁盘上已消失的静止单元卸载（`N removed`）、静止单元的配置整体替换（`N updated`，换配置不换服务对象，pid 与状态不受影响）、运行中的单元只计数（`N active`）并打一条 notice "restart them to apply changes"。解析失败的单元保留旧配置并计入 `N failed`——一次改坏的文件不该让一个正在跑的服务失去定义。活动单元不原地改配置：那是"热替换"，要处理部分成功、依赖重算、重启时机，不是一次文件重读该做的事。
- **`Ask=` 链接的累积性（已知边界）**：`reload` 里的 `apply_wants_links()` 只加不减，`disable` 之后 reload 不会移除该 `Wants` 条目，要重启才彻底干净。给 `Wants` 标记来源（记住哪条链接来自哪个 `WantedBy=`）是修法，但那是下一轮的事。
- **安装类动词（`enable` / `disable` / `mask` / `unmask`）只改磁盘**（§5.4）：`enable` 要先知道 `WantedBy=`，所以它要求单元已加载，没加载回 `no such unit (load it first)`；`disable` / `mask` / `unmask` 只认名字，允许 mask 一个"还没装上来"的单元名。`status` 的 payload 末尾带 `install=enabled|disabled|masked|unknown`，状态和磁盘对得上。
- **第二字段是"行的余下部分"**：`signal` 与 `setenv` 需要两个字段，第二个字段从第一个字段之后一直取到行尾并去空白。这样 `setenv A=two words` 不需要任何引号方案，而 `signal` 校验该字段不含空白。缺字段、空字段、超长字段都是拒绝，不是猜测。
- **信号只认表内的名字**：短名（`TERM`）、长名（`SIGTERM`）、小写与 1..64 的十进制都接受；`SEGV`/`BUS`/`FPE` 这类"事故型"信号不在表内，`0` 与 `64` 之外的值也不接受，所以打错一个字母得到的是拒绝，而不是把 0 号信号（存活探测）发给进程。
- **对未运行的服务发信号回 `not running`**：pid 已回收后发信号等于赌 pid 没被重用，宁可不做。
- **`setenv` 只影响之后启动的子进程**：管理器环境是最外层（DESIGN 9.4 的第一层），单元的 `Environment=` 在它之上，所以单元文件作者的决定不会被控制客户端覆盖。值可以含空格，空值是合法值；同名覆盖、表满（`HS_ENV_MAX`）报错、非法名（数字开头、含 `-`）报错。
- **`start` 失败时回的是这个单元自己的词**：`FAILED <id> <reason>` 里，只有 `rt.reason` 真的是 `dep-failed` 才说 `dependency failed`；单元自己失败时给的是 `status` 会打印的同一个词——`.mount` 是 `mount(2)` 的 errno 名（`badopt`、`eperm`），进程类是停止原因（`exec-failed`）。两种失败指向两份不同的文件：拿依赖的词说一个被 `mount(2)` 拒掉的挂载，读者会去改一个原本没问题的依赖。

- **停机窗口里的 `start` 是排队，不是 ok**：单元还在 `stopping` 时到达的 `start` 记进 `start_pending`，由 `after_stop()` 在停机结束后自己跑。它的应答从 `hs_ctl_on_state_word()` 来（状态词的旁听者），不是从落定回调来——请求不是在“一次操作结束”时结束的，而是在“排队的那次启动落地”时结束。所以：落地成 `started` → `DONE ok`；失败 → 那个单元自己的词；排队期间又来了一次 `stop`，启动被取消 → `FAILED the start was cancelled by a stop`。**`queued` 不是这条规则的判据**：一个已经交给 helper 的尝试被 `stop` 截断，落定的形状与排队那半一模一样——单元不是 `failed`（拒绝本身就是 `stop` 要的），什么也没挂上——如果这时答 `ok`，就是替一次没成功的尝试许诺。所以判据是"请求要启动、单元却下去了"：`stopped`/`unmounted` + `stop_requested` + 不是失败 → `the start was cancelled by a stop`，无论它排过队还是已经在飞（`mount-async.sh` 第 5 格两个客户端里，start 那一半拿的就是这句话，而不再是 `ok`；变异 `attempted-start-reads-as-ok` 把它改回"只有排队的才算取消"，那一格立刻红）。单元**自己**的失败是另一个答案，由 `hs_ctl_start_ok()` 先判，`enoent` 仍然是 `enoent`。
- **`list-jobs` 打印的是还没答的请求，一行一个**：`JOB id=17 verb=start unit=data.service phase=queued park=4 why="waiting for a stop to finish" age=120ms`，走 `DATA` 流，`DONE` 只回摘要（`jobs listed` / `no jobs`；没有行时没有 `DATA`，那句话就落在 stdout 上，与 `list` 的 `none` 同一个位置）。**`phase` 只有两个词**：`queued`（单元还没尝试这次启动，例如排在停机后面）与 `running`（已经交给状态机或系统调用，答复在别人手里）。`why=` 只在 `queued` 出现，词就是 `hs_service_wait()` 那一句，与 `status` 的 `wait="…"` 逐字相同——两个动词不许各说各话。`age=` 是这次等待已经多久，所以 `status` 说"为什么没起来"、`list-jobs` 说"欠谁多久了"，分工不重叠。**`park=` 是"这个请求在等什么"的指针**：一次 `stop` 换一次 `start`，那份意图记在单元上（`src/service/park.c` 的 `struct hs_park`），所以同一个停车位上的两个客户端打印**同一个** `park=`。这不是修辞：它让"取消其中一个就取消了共用的东西"变成外面看得见的断言（`stop-restart.sh` 第三格比较两行的 `park=`），而不是一句代码注释；也让日志里 `park 4: …` 和行里的 `park=4` 指同一个东西。**操作结束才消失，连接关掉不消失**：`list-jobs` 不记录历史，历史是日志里的结局行；行尾一个 `unattended` 表示没人听这个答复（job 照跑，结局只落日志）；一个空表说的是 `no jobs`（没人被欠）而不是 `none`（什么都没装）。
- **等待行里只放"请求自己的事实"**：`verb`（要的是什么）、`queued`（这次启动还没被尝试过）、`cancelled`（客户端撤了它）。`phase`、`why=`、`age=` 都不是存的：前两个从单元读，第三个从 `held_ms` 算。两个布尔摆在一起容易被读成一个隐式状态机，所以边界写在这里：它们**不互斥**——一个排在停机后面、随后被客户端取消的启动，既是 `queued` 又是 `cancelled`（取消也要在"排在后面"和"已经在飞"两种情况下说得对），所以不能合成一个枚举。等哪天出现第三个请求事实，那才是把这三个字段收敛成"枚举 + 位"的时候；在那之前加枚举只会把两件正交的事硬塞进一格。
- **脱落不是取消，结局行不是答复**：客户端断开只让它名下 job 的 `listener` 变空，日志一句 `job 17 start x.mount: the client left, the job goes on`，操作继续；能取消的只有 `cancel` 与 `stop` 两条路。所以每个 job 结束时先写结局行再考虑答复：`job <id> <verb> <unit> result=ok age=Nms` 或 `result=failed reason="…" age=Nms`（`HS_LOG_NOTICE`）。理由不是礼貌而是可观测：无人看管的操作如果只在那个可能已经不在的 socket 上留话，它在系统里的唯一痕迹就剩单元状态——那正是这一层要消灭的隐式。变异 `detach-frees-the-job`（跟着客户端一起死）、`outcome-line-left-out`（不写结局）、`unattended-left-unsaid`（不承认没人听）各钉一面。
- **机器自己开始的启动也有结局行，一句话，不跟 job 抢**：`activation <unit> cause=<boot|gate|ask|trigger|socket|timer|restart> result=ok age=Nms` / `result=failed reason="…" age=Nms`（`HS_LOG_NOTICE`，`src/service/outcome.c`）。没有请求者的启动——开机、给别人的 `Gate=` 垫底、`Ask=`、触发、连接、定时、重启策略——过去只能在事后从状态词反推它成没成，那正是这一层要消灭的隐式。三条规则把它钉死：**一，客户端要的启动没有 activation 行**（它的真相是 job 的答复，两行就是两个真相源）；**二，标记记在"决定"处而不是"发起"处**（重启策略先把单元停 200ms 再起，标记挂在单元上，三条重启路都继承同一个原因，不用各自再记）；**三，还没走完的请求不说话**（停在 `Gate=`、排在停机后、等冲突离开，三个标记一在就不写——否则"还没开始"会被写成"失败"）。判定词不是新造的：`hs_service_outcome()` 同时供 job 结局行和 activation 行使用，所以同一次启动从两扇门读到的答案是同一句。一次性的 unit（`Ready=exit`）跑完就 `stopped`，中间没有 `started` 那一格，所以"没标记就算发生了"是唯一的读法——把"单元没起来"当成失败，会把一次干净的退出读成故障（变异 `oneshot-read-as-a-failure`）。`cause=restart` 报的是**启动**成败，不是服务健康：`Ready=simple` 在 spawn 时就 `ok`，同一个毫秒内退出的服务仍然是 `ok`，和客户端 `start` 它的答复一字不差。

- **结局行有读的位置：`list-done [n]`，不是一个 flag**：`list-jobs` 答"还欠什么"，日志答"刚结束了什么"，而日志是流、不可查。结局行因此边写边进一个 16 格的环（`HS_OUTCOME_KEEP`，`hs_supervisor` 的 `done[]`），`list-done` 把它读出来，一行一个、**旧到新**：`JOB id=17 verb=start unit=data.service result=ok age=120ms` / `JOB id=9 verb=restart unit=x.mount result=failed reason="enoent" age=2006ms` / `ACTIVATION unit=data.service cause=gate result=ok age=3ms`。第一词是种类，和 `list-jobs` 的 `JOB` 并列——`verb` 只属于请求，`cause` 只属于机器，一行里不会同时出现，所以"这个启动有没有人问过"读第一词就知道。**两处由同一个函数写**：`hs_supervisor_say_outcome()` 按记录落日志、入环，行是同一句的另一种排版，于是"视图说了一件日志没说过的事"在结构上不可能（变异 `finish-filed-nowhere`、`a-request-filed-as-an-activation` 各钉一半）；测试反过来对拍——`age=` 必须等于日志里那个 job 的 `age=`（`list-done.sh`）。**为什么不是 `list-jobs --done`**：解析器没有 flag 概念，`list-jobs <unit>` 已经被拒；一个动词回答一个问题——"还欠什么"和"刚结束了什么"是两张表，不是一张表的两个视图。**为什么不是"多久之前"**：`age=` 一律是"这件事存在了多久"，和活行里的 `age=` 同一个意思，新加字段 `took=`/`ago=` 只会让同一个词在不同行里换意思。**环是窗口不是历史**：满 16 覆盖最旧，问 `list-done 20` 不报错地给 16——但 `list-done 0` 与 `17` 要拒绝并点名上限（0 不是"最新的 0 个"，那是问错了问题）；窗口的边界可断言——堆 20 次结束之后，第一行必须是第 `n-15` 个（`list-done.sh` 末格）。

- **`cancel <id>` 取消的是请求，不是单元**：号码来自 `list-jobs`，应答 `DONE job <n> cancelled`。**排队中的启动没有"试过"这回事，而停车位是单元上的一份状态**（`start_pending`：一次 `stop` 换一次 `start`），所以取消它不是把一个请求撕下来，而是撤掉那份状态——同一单元上排着队的**每个**客户端都收到 `FAILED the request was cancelled`。只答一个、把另一个留在"没人会跑的启动"上等，是把一个客户端挂死；这也是变异 `cancel-answers-one-waiter` 抓的点（活口的样子更难看：另一个客户端等到的是一句 `the start was cancelled by a stop`——对，但说的不是它自己的请求）。已经试过的那一半（`running`，或者 `restart` 已经进了它的启动半程）没有可撤的东西，取消就是发一次 `stop` 并给这行打一个 `cancelled` 标记：它最后的答复因此说的是"这个请求被取消了"，而不是"单元后来怎么样了"——没有这个标记，被取消的 `restart` 会在停机半程结束后照样把单元拉起来，取消反倒成了它所取消的那个动作。`stop` 本身不接受取消：撤掉一次 `stop` 是"再启动一次"，那是新请求、新号码。**号码是所有人的把手，不只是原客户的**：没人听的 job 一样能按号取消（`mount-async.sh` 末格把客户端杀掉、再用另一个连接取消它），否则一次断线就等于把操作锁死在系统里。`cancel-leaves-the-park`（只答不撤）与 `cancel-answers-one-waiter`（只答一个）各钉一半。
- **号码分两种：能指认的永不复用，只能看的可以回绕**。job 号是把手——`cancel` 拿它指一个请求，所以花掉就不回绕，2^64 次之后拒绝新请求；停车位号是标签——只在行和日志里被读，没人拿它指任何东西，所以 2^64 之后从 1 再来。把标签也做成"耗尽拒绝"，等于在 2^64 次停机之后拒绝排队一次启动：拿一个没人用得上的围栏换一次真的功能丢失。

**停车位有名字（`struct hs_park`），因为它会被几个请求共用**：`start_pending` 那个布尔说的是实话，但说不出口——两个客户端在等同一件事，日志点不到它，`list-jobs` 也只能猜两行是不是同一件事。现在它带号码、带建立时刻，`list-jobs` 打印 `park=`，日志打 `park 4: …`。名字的用处只有一个：让"一个单元一个车位"可以被**断言**，而不是被相信。
- **撤掉停车位与"要不要再发一次停止命令"是两件事**：`hs_supervisor_stop()` 在 `RunStop=` 已经在跑（`stop_pid > 0`）时提前返回——它只是加入那一次停机，不该再 spawn 一个清理子进程。但"加入"不等于"什么都不做"：清 `start_pending` / `waiting_deps` / `waiting_conflicts` / `triggered`、解除重启定时器、置 `stop_requested`，全部排在那个提前返回**之前**。排在后面就会留下一个停车位，`after_stop()` 照着它把单元拉起来——客户端收到的是"请求已取消"，单元却起来了，这正是"替一次没跑过的启动许诺"在更下面一层的复刻。`stop-restart.sh` 第四格就是这一格：`RunStop=/bin/sh -c 'sleep 1.5'` 还在跑时排队一个 `start`，再 `cancel`，落定后单元必须是 `stopped`（变异 `park-survives-a-join` 把提前返回挪回清车位之前，那一格立刻红）。
- **请求号码是花掉的，不是回绕的**：号码到 `ULONG_MAX` 就拒绝新请求（job 表满与号码耗尽回同一句话 `no room for another job`）。一个客户端可能还拿着旧号码来 `cancel`，号码重用就意味着取消别人的请求；2^64 次请求在真实机器上到不了，但"承诺过唯一"就得是唯一。
- **状态变更只走 `hs_supervisor_start_with_deps` 与 `hs_supervisor_stop`**：客户端不能让服务进入管理器自己不会进入的状态，依赖传播对客户端自动生效。
- **运行时加载与卸载（`load` / `unload`）**：`load` 只登记定义，绝不启动——启动是另一个动词，`load` + `start` 必须可以分别重试。`load` 走的是与启动期完全相同的 `hs_unit_load()`，所以控制面不会接受文件加载器拒绝的东西。每次加载/卸载后整张依赖图重算：迟到的单元可以补上别人缺的 `Gate=`。重算会把"由于依赖缺失判定的失败"复位——那是对图的一个结论，不是事实；文件补上之后依赖方必须能复活（`test-loading` 的 `missing-requirement-revives` 就是钉这个）。`unload` 只接受静止的服务（`stopped`、无 pid、无待重启/待启动/等待依赖/定时器），且没有任何别的单元还在 `Gate=`/`Reach=`/`Ask=` 里命名它，否则回 `still active` / `still required by another unit`，不做"顺手停掉"的惊喜。
- **socket 权限 0600，路径默认 `/run/helmsman/control`**（`--control=PATH` 覆盖）。管理 socket 是 root 操作；组访问是部署决策，不做默认。
- **连接 fd 必须 close-on-exec，且断开时显式 `hs_loop_del_fd()`。** 只有 `close()` 是不够的：服务的子进程会继承控制连接的 fd，引用计数不归零，epoll 里的注册不会消失，于是每个已断开的连接都留下一个水平触发的 `EPOLLHUP`，事件循环空转、后续命令全部超时。这个故障只在"控制面 + 真子进程"同时出现时才会暴露，集成测试里 `start` 之后的连续 `list` 是它的回归用例。
- **连接上限 8，行上限 512 字节**。超长行回 `FAILED 0 line too long` 并断开，不无限缓冲。
### 9.1.2 两个权威，各守各的表

**一句话规则：Job 说"这次操作走到哪"，单元说"这个服务现在什么状态"，两者互不覆盖。** 不是 Job 赢，也不是 Service 赢——各自只对自己的表负责。这条规则必须先于代码存在，因为"给 `hs_job` 加一个 `phase` 字段"和"把 Job Phase 变成一个状态机"在代码上只差几十行，在后果上差一个真相源。

| 事实 | 唯一写者 | 回答的问题 | 谁读 |
| --- | --- | --- | --- |
| Job Phase（`queued` / `running` / 终态） | Job 引擎（`src/control/waits.c`） | 这次操作推进到哪一步 | `list-jobs`、排障的人 |
| 服务状态（`starting` / `started` / `stopping` / `stopped`） | 四态机（`src/service/state.c`；入口只有 `hs_supervisor_start_with_deps()` 与 `hs_supervisor_stop()`） | 这个服务现在能提供什么 | `status`、依赖门控、重启策略 |
| 结局（`result`） | `hs_service_outcome()` 一个判词 | 这次启动 / 停止成没成 | job 结局行、`list-done` |

**看起来矛盾、其实合法的组合是常态**：`Job: running` + `Service: stopped` + `Operation: start` —— 操作在跑，服务还没起来。这不是要仲裁的冲突，是两张表各说各的；`status` 说"这个单元现在是什么"，`list-jobs` 说"你等的那件事走到哪了"。

**不合法的组合是断言，不是仲裁**：`Job: queued` 而 `Service: started`（操作还没开始，服务却已经是这次操作要的结果），或者 `Job: running` 而它的完成条件早已满足（该落终态还挂着）。出现这两种是 BUG，不是"谁赢"——所以它们是断言的位置，不是设计选择的位置。

**Job Phase 的合法转换只有这几条**。终态不在表里：终态是结局环里的一条记录（§9.1.1 的 `list-done`），答完即消失，"消失"本身就是终态的可见形式。

| 从 | 到 | 触发事件（谁推的） | 条件 |
| --- | --- | --- | --- |
| —（不在表里） | `queued` | 命令层占座（`hs_ctl_job_open()`） | 表里有空位；**先占座，再动手** |
| `queued` | `running` | 操作真的开始了：状态机收到这次启动 / 停止，或 helper 的 `mount(2)` 已经 fork | 这是"试过了"的唯一判据，也是 `phase=queued` 唯一能下的定义 |
| `queued` | 终态 `failed` / `cancelled` | 排队期被撤：`cancel <id>` 撤掉停车位，或一次 `stop` 抢先 | 撤的是那份**意图**（`struct hs_park`），不是单元 |
| `running` | 终态 `ok` / `failed` | Job 引擎按 verb 的完成条件判定 | 见下表 |
| `running` | `queued` | — | **禁止**：倒退会把"试过了"抹掉，那正是隐式状态的来源 |

**终态条件按 verb 说，不按状态词说**——这就是"服务状态是输入，不是判决"的具体形状：

| verb | 这次操作的完成条件 | 为什么不是别的 |
| --- | --- | --- |
| `start` | 单元到 `started`；或这次启动已被判失败（`hs_service_outcome()` 给出的词） | `Ready=exit` 的一次性单元跑完就是 `stopped`，中间没有 `started` 那一格，所以判 ok 靠"三个等待标记为空"，不靠 `started` |
| `stop` | 单元到 `stopped` | 停的完成就是停下来了；`RunStop=` 还在跑时它没停 |
| `restart` | 停那半和起那半各自满足自己那条 | 两段共用同一个号码：客户端问的是一次 restart，不是两次操作 |

**三条禁令**，每条对应代码里一处容易违反的地方：

1. **Job Phase 不得写 `svc->rt.state`**。job 记录"我推进到哪"，让服务变状态的是命令要的那个动作本身，不是 job 的记账。谁都能改的表不是表。
2. **服务状态变化不能直接替 job 宣布完成**。它只是 Job 引擎的**输入**，判定权在 job 侧、按上表的完成条件。今天的 `hs_ctl_on_state_word()` 已经是 job 侧判定（按 `verb` 和 `want` 决定答什么），但它的**位置**在状态回调里，读起来像状态在宣布结局——显式化 phase 的第一步就是把它搬到 Job 引擎名下（`hs_ctl_job_step()`），而不是再加一个字段。
3. **终态不可逆、号码不复用**。答完即离开 job 表，只留在结局环里；同一个号不会第二次出现在 `list-jobs`，也不会被第二个客户端用上。

**为什么不能只加字段**：字段只是把今天从单元推导出来的值抄了一份。要定的是"谁有权改它、什么事件能改它、改到什么为止"——这三件事不定下来，加字段就是两个状态源互相覆盖，比原来的隐式更难查。所以规则先进文档（这一节），代码后动（§2 第 1 条里"`phase` 读自单元"的那句也随这次一起改写）。

### 9.1.3 一个意图表，一步一个决定

**声明式的目标，命令式的边。** 每个单元只有一条意图（"我要它起来 / 我要它下去 / 无所谓"），写意图的人很多（客户端、开机、`Gate=`、`Ask=`、连接、定时、重启策略、取消），但**做决定的只有一处**：`hs_coord_step()` 读意图 × 现状，选出**下一步**是"发启动"还是"发停止"还是"什么都不做"，然后调用已有的执行者（`hs_supervisor_start_with_deps()` / `hs_supervisor_stop()`）。这不是把四态机换掉——边表还是那 11 个事件，`hs_state_apply()` 还是唯一的写者（§9.1.2）。

| 字段 | 唯一写者 | 意思 |
| --- | --- | --- |
| `svc->intent`（`UP` / `DOWN` / `NONE`） | `hs_coord_want()` | 这个单元**应当**在哪。后说的覆盖先说的：请求不是命令队列，是一句"它该在哪" |
| `svc->intent_gen` | 同上，**只在意图真的变了时 +1** | 第几次"想要"。两个客户端在同一个意图里排队，拿同一个号 |
| `svc->begun_gen` | `hs_supervisor_start()`，**只在 `HS_EV_START` 真的被接受时** | 机器已经为第几代意图动过手 |

**这三行就是"排队还是已经试过"的全部。** `queued ⟺ begun_gen < job->gen`：job 在占座时记下当时的 `intent_gen`，之后只有"启动事件真的被四态机接受"能把它翻成 `running`。今天这一步是从 `park.used` **推导**的（"单元还在停，所以这次启动没试过"），推导错一格就是印一行 `running` 说一件没发生过的事；现在是两个计数器比大小，翻转点只有一个，`cancel` 撤掉停车位也不会让号说谎。变异 `queued-phase-read-as-running` 仍然钉这一格。

**一次性单元不需要"永远 running"的错觉**：`Ready=exit` + `Stay=no` 的单元跑完就是 `stopped`，而它的意图已经达成。所以一次成功的运行、且没有 `Stay=` 要求它留下时，**协调器把自己那张表的意图改成 `DOWN`**——"我要它起来"在它起来并好好结束之后就兑现了。这正是纯声明式模型会翻车的地方（`desired=running` 对 `current=stopped` 有差值 → 无限重启一个成功的单元）；差别不在模型，在于**谁有资格改意图**：只有协调器自己知道这次运行是"达成"还是"掉了"。

**`Ask=` 是一条不留凭据的意图**：`Gate=` 过来的启动有人等（凭据/job），`Ask=` 过来的没人等——同一条意图，一个 `hold=false`。它不产生 job，也就不会有答复；但它仍然走同一个门、同一张表、同一次 `begun_gen` 记账。

**重启策略是协调器的一条规则，不是一个机制**：`after_stop()` 判定"该再来一次"时不下手，而是把意图改回 `UP`（`intent_gen` +1，原因 `restart`，计数已由 `RestartLimit=` 的窗口管着），然后由 `step` 动手。这样"这次重启是谁要的"在意图表里有一行，`list-jobs` 与 `activation` 行读的是同一行。

**凭据（job）不消失，它退到该在的位置**：它不再是"操作的状态机"，只是"谁在等 + 他要什么 + 他这一代试过没有 + 他什么时候算完"。完成条件仍按 verb 说（§9.1.2），判词仍是 `hs_service_outcome()`，结局仍进那个环。协调器没吃掉任何一条已经挣来的能力。

**为什么不干脆纯声明式**：三条硬理由，写在这里免得以后再争——一次性单元（上面那条）；`Ask=` 与 `Gate=` 的差别是"试不试"不是"要不要"，声明式目标只有二元值；以及"这次启动成没成"必须能指认到**这一次**，而订阅状态变化的薄等待器分不清两次启动（两个客户端、一次中间失败）。K8s 自己留着 Job 对象，就是第一条。

### 9.1.4 订阅与异步应答

- **`subscribe` 把一条连接变成流**：`DONE <id> subscribed` 之后，这条连接上每发生一次状态迁移就来一行
  `EVENT <unit> <state> reason=<r> exit=<n> signal=<n>`；`unsubscribe` 退出订阅、连接回到"一问一答"。事件没有 id——它不回答任何请求，它只是发生。单位、状态、原因是固定词表（`starting`/`started`/`stopping`/`stopped`/`failed`，以及 `hs_stop_reason_name()` 的那几个），单元名不含空格，所以三者都不转义、客户端按空格切即可。
- **只有状态迁移，没有日志**：能轮询的东西（`status`、`catlog`）不需要推；轮询不到"这一刻变了"才需要。日志增量是另一套语义（丢字节、按服务环形缓冲），真要做应该在 `catlog` 上加 `follow`，而不是让事件流兼职。
- **`failed` 是派生词不是状态**：它的意思是"停着，且停的原因算失败"。订阅者因此不必知道 `hs_state_is_failed()` 那张表就能区分"它做完了"和"它倒了"。依赖失败导致没启动也是迁移，也发一行（`test-supervise` 的 `events` 用例钉住）。
- **发源点只有一个**：`report_state()`——启动成功、exec 失败、退出、停止都汇到它。依赖失败那条从不经过 `report_state()`（`mark_failed()` 直接 `hs_service_announce()`），所以旁听者挂在 `announce()` 上而不是 `report_state()` 上：挂在后者会漏掉“从来没起来”的那一类，而那一类恰好是排队启动最可能的结局。这是"订阅者听到的恰好等于日志里写的那一行"的原因，也是不会漏发/重发的保证。
- **应答走进每个连接的出队缓冲，不直接写 socket**：上一版是阻塞 `write()`，一个不读的客户端（`catlog` 打了半个终端就挂住、或订阅者睡死）能把 PID 1 卡在写系统调用里。现在 fd 是 `O_NONBLOCK`，回复与 `EVENT` 都 append 到每连接 8 KiB 的缓冲（`struct hs_ctl_out`），可写事件来了再冲刷；缓冲满 = 这个客户端不想读了，直接断开并记一条 warn，绝不为了它阻塞。
- **缓冲是先紧后冲**：`hs_ctl_conn_send()` 在缓冲过一半时先冲刷一次再 append，所以一条几千字节的 `catlog` 不需要一次性装进队列——只有真正不读的客户端才会走到"满"。
- **整行或没有**：append 只接受完整的一行，半行会让下一条回复接在别人后面。冲刷前的压缩只做一次 memmove，不做环形缓冲：8 KiB 里绕来绕去的复杂度换不来任何东西。
- **`shutdown` 前冲一次队列**：循环停下来之后没人再冲刷，所以这条命令的应答先 `hs_ctl_flush_all()`（最多 poll 100 ms）再关服，"正在关闭"不会变成客户端看到的掉线。
- **订阅者断开就是普通断线**：没有清理逻辑，也没有"最后一个订阅者走了要做什么"——事件推给连接，连接没了就不推。
- **写一个已经断开的 socket 不能杀死管理器**：`send(..., MSG_NOSIGNAL)` 写控制连接，`main()` 里还把 `SIGPIPE` 置为忽略。两道都要，因为它们的失效条件不同：`MSG_NOSIGNAL` 只管这一个 socket，`SIG_IGN` 管所有还没来得及被 epoll 报成 `EPOLLERR` 的写。核对待 fork 的子进程：`child_signals()` 在 exec 前把 `SIGPIPE` 复位成 `SIG_DFL`，服务的行为不被管理器改掉（`yes | head` 该死还是死）。PID 1 本身有内核兜底，这条主要是给 `--allow-non-pid1`：开发模式下管理器不该被一个客户端挂断带走。
- **epoll 报 `ERR`/`HUP` 先于写**：循环里先看 `HS_EV_ERR|HS_EV_HUP` 再处理 `HS_EV_OUT`，所以"客户端已经走了"这条路径绝大多数情况下走不到写，走不到写就不会有 `EPIPE`。剩下的窗口是 RST 在 `epoll_wait` 返回之后、`send` 之前到达，这个窗口按微秒算，只能靠上面两道兜住，测不出来——所以 `tests/integration/hangup.sh` 断言的是"管理器还活着、还答得动、并且记了一条 warn"，不是"必须观察到 `EPIPE`"。
- **fd 的两个保证在 accept 处当场兑现**：`FD_CLOEXEC`（服务不能继承控制连接，否则断开后 epoll 里留下永远 HUP 的死注册）与 `O_NONBLOCK`（冲刷永不等客户端）。任一个 `fcntl` 失败就关掉这个连接并记一条 errno——注册一个"丢了保证"的 fd，等于把一个已经踩过的 bug 换个入口再放进来。
- **`arm_write` / `disarm_write` 失败也要断开**：注册 `EPOLLOUT` 失败意味着队列里的字节永远不会被通知发送，客户端会一直等一条已经写好的回复；注销失败意味着水平触发的可写事件会被无限投递，循环空转。两种都不是"留在那里下次再试"能解决的，所以它们返回错误，由调用方 `drop_conn()`。
- **有控制面时不自动退出**：`quit_when_idle` 只在没有控制面的开发模式下启用，"全部停了"是客户端可以再拉起来的状态。
- 客户端 `helmsmanctl` 只做"连一次、发一条、打一行"（`subscribe` 是唯一例外：发一条，然后一直打），重试/等待属于管理器。

### 9.2 通知面（服务 → 管理器）

精确兼容 systemd 的环境变量约定，零库依赖：

- `$NOTIFY_SOCKET` + `READY=1` / `STATUS=` / `RELOADING=1` / `STOPPING=1` / `MAINPID=` / `WATCHDOG=1` / `ERRNO=`
- `$WATCHDOG_USEC` / `$WATCHDOG_PID`
- `$LISTEN_FDS` / `$LISTEN_PID` / `$LISTEN_FDNAMES`
- `$INVOCATION_ID` / `$JOURNAL_STREAM`
- `RuntimeDirectory=` / `StateDirectory=` / `LogsDirectory=` / `CacheDirectory=` 对应的环境变量（只是建目录 + 告知路径，与隔离无关）

`sd_booted()` 依赖的 `/run/systemd/system` **默认不创建**，提供显式开关。

- **通道属于单元的身份，不属于管理器。** `NOTIFY_SOCKET` 是管理器建的：`chmod 0600` 之后只有 root 能写，于是 `Ready=notify` 配 `User=` 的单元永远发不出 `READY=1`——每条都被内核回 `EACCES`，服务卡在 STARTING 直到 `TimeoutStartSec=` 把它杀掉，而单元文件里没有任何一个键能修好这件事。现在 bind 之后按单元的 `User=`/`Group=` 用 `hs_cred_resolve()` 解析出 uid/gid，root 管理器下 `chown()` 给它们（只有一侧要降权时另一侧传 `-1`），最后仍然 `chmod 0600`。名字解析不了时不在这里报错——那是启动该报的错，通道此时保持 root 所有就是它诚实的中间状态。`tests/integration/notify-user.sh` 需要 root（没有 setuid 就没有第二个身份），非 root 跳过。
- **没有凭据就没有就绪。** 这个 socket 上设了 `SO_PASSCRED`，内核给每条消息附带发送者的 pid/uid/gid，所以"消息说自己就绪"和"内核说这条消息来自服务的 pid"是两件事。原先只拒绝"有凭据且 pid 不符"，`have_cred == false` 时照样解析——那条路正常不会走到（内核必附凭据），但它是唯一能绕过 pid 校验的路。现在没有凭据直接丢弃，非正 pid 也丢弃；判定单独成 `hs_notify_peer_ok()`，这样"哪种发送者算服务"可以脱离事件循环测（`test-notify`）。

### 9.3 事件订阅

一条连接订阅，一条连接下令。订阅可指定单元名或"全部失败事件"，管理器在状态变化时推送。这是 dinit monitor 的泛化。

### 9.4 服务的环境变量（学 dinit，不学 systemd）

**基线：服务继承管理器的环境，不重置。** 管理器自己的环境由谁启动它决定，我们不设默认 `PATH`、不注入 `LANG`、不剔除任何变量。

systemd 的做法相反：清空成一份固定环境，`PATH` 写死成 `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin`，其余靠 `PassEnvironment=` 逐个放行。这条路我们不走——它让"我在 shell 里能跑，配成服务就跑不了"变成常态。

构造顺序**不可调换**：

```
1. 管理器的环境（原样继承）
2. `ExportPasswdVars=` 打开时（默认）：注入 USER / LOGNAME / HOME / SHELL / UID / GID
3. HELMSMAN_SERVICE=<单元名>
4. `EnvironmentFile=` 指定的文件，逐行覆盖（同名变量以后者为准）；可以写多行，按出现顺序读，后读的赢。一个文件一行 `KEY=value`，`#` 开头与空行忽略，`-` 前缀表示"允许不存在"；不带 `-` 的文件读不到就是启动失败，不是带着半份配置起
5. 单元文件里的 `Environment=` 键（若有），最后覆盖
```

层叠里还有一层是给控制面留的：`helmsmanctl setenv` 设置的管理器环境插在**第 1 层与第 5 层之间**（实际顺序：继承环境 → 控制面设置 → `Environment=`），因为对客户端来说它是"管理器这一侧的环境"，而单元文件作者写的 `Environment=` 必须仍然能覆盖它。这是 M3 已落地的部分：`hs_supervisor_setenv()` 持有的表由 `hs_proc_spawn()` 在 fork 后的子进程里先于单元的 `Environment=` 应用，`tests/integration/control.sh` 用两个 oneshot 服务验证了"客户端设置能被继承"和"`Environment=` 能压过客户端"。

**一条赋值只有一个判定**（`src/util/env.c`）：`Environment=` 和 `helmsmanctl setenv` 共用 `hs_env_assignment_ok()`——名必须是 POSIX 名（字母、数字、`_`，不以数字开头，< 64 字节），值 < 256 字节，单元里最多 64 条。从前单元文件这条门松得多（`Environment==x` 能过），等于让同一个变量在两个入口有两种合法性，现已统一。

第 2 步必须早于第 4 步：``EnvironmentFile=` 里写 `SHELL=/bin/zsh` 就是要生效，不能被 passwd 派生的值盖掉。顺序反了会表现成"配了不生效"，且极难查。

**实现位置**：`src/service/env-file.c` 的 `hs_env_file_apply()`，在 `hs_dirs_prepare()` 之后、`RunBefore=` 之前调用——所以文件里可以写 `$RUNTIME_DIRECTORY`，而 `RunBefore=` 看到的就是最终环境。读文件发生在**管理器里、fork 之前**：坏行是有文件名的日志（`/etc/conf:7: not a KEY=value line`），不是子进程还回来的一个 errno。值不加引号处理、不展开变量、不做 shell 语法：配置文件不该是一门语言。

- `PATH` 不做任何处理。要改就在 `EnvironmentFile=` 或 `Environment=` 里改，显式写。
- 变量替换（`$VAR` / `${VAR:-x}`）用的是**该服务自己的环境**（含 `EnvironmentFile=` 层叠）。
- `helmsman-check` 离线检查用的是 **daemon 的环境**，与 daemon 实际行为可能不同，必须打一次警告；`--online` 时用控制面拿到的远端环境，不打警告。

---

### 9.5 边界对象：按身份删除，不按名字

控制 socket 和每个 `.socket` 单元的监听路径都是"文件系统里的一个名字指向我们创建的对象"。名字会被替换，所以清理不能只认名字：

- **控制 socket 的接管规则**：启动前 `lstat` 目标路径。不存在就建；存在、是 socket、且属主是本进程 uid，才当作上次启动留下的，`unlink` 后重建；其他情况（普通文件、目录、符号链接、别人的 socket）回 `-EEXIST` 并在日志里说明——为了让自己的路径可用而删掉别人的文件，是比启动失败更坏的结果。`bind()` 之后 `lstat` 记下 `st_dev`/`st_ino`，之后任何清理（`chmod` 失败、`hs_loop_add_fd()` 失败）只删与这个身份相同的对象。
- **`FD_CLOEXEC` 不是"设一下"**：`SOCK_CLOEXEC` 建 socket 是意图，`fcntl(fd, F_GETFD)` 确认它真的置上了，失败就关 fd 返回——一个漏进服务子进程的监听 fd，等于让服务能对管理器说话。
- **`chmod(path, 0600)` 的失败是启动失败**，不是警告：权限没设上就是"别人也能下命令"，这件事不能带着继续跑。
- **关闭路径与打开路径用同一条规则**：`hs_control_close()` 原先 `unlink(path)`，删除的是"名字"——运行期把那个路径换成别人的文件，退出时就会顺手删掉它。现在 `hs_control_open()` 在 `chmod` 成功后记下 `ctl->bound`（`bind()` 返回的那个 `lstat` 结果），关闭时走同一个 `discard_bound_socket(path, &bound)`，身份不匹配就不动。`tests/integration/control-cleanup.sh` 用一个替换成普通文件的控制 socket 验证：管理器退出后那个文件必须还在、内容不变。
- **`Ready=notify` 的通道同样两头都按身份**：bind 前要求"不存在，或属于本进程/即将接手该 socket 的那个身份"（否则 `User=` 单元二次启动会把自己上次的残留当成外来文件而拒绝启动），bind 后记下 `dev`/`ino`，关闭时只删身份匹配的那个。`tests/integration/notify-replacement.sh` 两条路径各钉一次：运行中换成普通文件 → 停止后必须存活；预置普通文件 → 启动必须失败且报 `refusing to replace it`。
- **`.socket` 单元同理**：监听路径上已有普通文件、符号链接或别人的 socket 时 `bind` 回 `-EEXIST`，不再先 `unlink`；每个监听器记住自己创建对象的 `dev`/`ino`，`close_all()` 只删身份仍然匹配的那个。
- 抽象命名空间没有文件，上述校验整体跳过（`spec[0] != '/'`）。

## 10. 进程监督

### 10.0 停止顺序（含 `RunStop=`）

`stop` 的完整顺序，写下来是因为每一步都有"不做会怎样"的理由：

1. 先停硬依赖它的服务（`hs_supervisor_stop_dependents`），它们不能活得比依赖久
2. 状态机 `STOPPED → STOPPING`（非法转移仍然报警，不静默折叠）
3. **有 `RunStop=` 就先跑它**，记在 `svc->stop_pid`；这段不占用主进程的 pid 格
4. `RunStop=` 退出（被 reap 到 `stop_pid` 匹配）→ 才给主进程 `SIGTERM`
5. `TimeoutStopSec=` 到点：`RunStop=` 还活着就 `SIGKILL` 它，并照样给主进程 `SIGTERM`；主进程还活着就 `SIGKILL`。预算是**从停止开始算的总量**，命令吃掉多少，主进程就只剩多少（`0` 表示不设上限，不是立刻）
6. 主进程被 reap → `STOPPING → STOPPED`，然后才做重启判定

三条"不做会怎样"：

- **`RunStop=` 的预算就是 `TimeoutStopSec=`**：一个挂住的关闭脚本不能把整台机器的关机卡住，也不能因为它是"我们自己写的"就给它无限时间。
- **主进程在 `RunStop=` 还没跑完时自己退出了**：停止照常完成，剩下的只是等那个子进程被 reap；如果重启策略要重启，**等它退出再重启**（`start_pending`），不把两代进程同时交给一个关闭脚本。
- **`RunStop=` 起不来**（exec 失败）：打一行警告，退回直接 `SIGTERM`。关闭流程不能因为"优雅的那一半"失败而完全不做。

`RunStop=` 继承服务的 `Environment=`、`WorkingDirectory=` 和 `StandardOutput=`：它跑在服务跑过的那个世界里，不是跑在管理器的默认世界里。

### 10.0.0 `RunStopPost=`（在服务消失之后）

唯一一个能看见"这一代怎么结束的"全部四种方式的钩子：正常退出、崩溃、被请求停止、以及根本没起来的启动失败。所以它是清理的位置：解锁、删 pid 文件、删 socket 文件、告诉外面一声。

- **`after_stop()` 开头触发**，在依赖通知与重启决策之前：清理命令属于刚结束的那一代，不属于可能马上就来的下一代。`stop_post_ran` 保证一次结束只触发一遍——通向 `stopped` 的路径有好几条，命令只有一套。
- **一条一条、按书写顺序**，`stop_post_done` 记进度；每一条都是独立的 PID 1 子进程，继承服务的 `Environment=`、`WorkingDirectory=`、`StandardOutput=`，没有继承描述符，没有就绪通道。
- **退出不改状态**：单元已经 stopped，清理脚本失败是一条消息，不是判决。非零只记 `RunStopPost exited (status N)`，然后照样跑下一条。
- **不等它，但也不假装它不存在**：重启可以已经在路上；`hs_supervisor_idle()` / `hs_supervisor_settled()` 把 `stop_post_pid` 算进"我这里还有东西在跑"，所以管理器不会在自己的清理命令还活着的时候退出。与 systemd 的差别是可见状态：systemd 在 `deactivating` 里等，我们状态已经 `stopped`——四态里没有第五个"还在收拾"，用 idle/settled 兜住同一件事。
- **`start` 重置 `stop_post_ran`**：下一代的结束是下一代的尾巴。
- **清理也受 `TimeoutStopSec=` 约束**：没有人等它，正是它必须有自己的撤回手段的理由。一条 `RunStopPost=` 挂住会让 `settled` 永远为假——机器因为一个没人在等的脚本而无法下电。所以 `hs_stop_post_begin()` 在第一条命令出去时就把这只单元停止预算装上（`on_stop_post_deadline`），到点 `SIGKILL` 并置 `stop_post_abandoned`；正常跑完或放弃时由 `hs_stop_post_exit()` 清掉。systemd 用同一个 `TimeoutStopSec=` 覆盖 `deactivating`，我们用它覆盖"停止之后"。
- **`hs_supervisor_stop()` 对 `stop_pid > 0` 幂等**：已经在跑 `RunStop=` 时再收到一次停止（`STOPPING` 状态下事件返回 0、随后 `pid > 0` 继续往下走）会 spawn 第二个关闭脚本并覆盖 `svc->stop_pid`——第一个 pid 从此不属于任何单元，被 reap 成 `reaped unknown child`，两个脚本同时改同一批文件。关闭脚本是"关一次"的脚本，不是"关几次都行"的脚本。

### 10.0.0.1 `RunAfter=`（在服务起来之后）

`RunStopPost=` 的镜像，但它们的退出**故意不对称**：清理命令失败是一条消息，启动命令失败意味着这次启动没有发生。

- **挂点有三个，因为"起来"有三种含义**：`Ready=spawn` 在 fork 之后就算起来（`spawn_main()` 进 `STARTED` 之后）；`Ready=notify` 在 `READY=1` 之后（`notify.c`）；`Ready=exit` 在主进程成功退出之后（`on_reap()`，`STARTING` + 退出 0 且列表非空时先不 apply 事件）。
- **oneshot 是门，不是尾巴**：单元停在 `STARTING`，主进程那个退出状态存进 `start_post_status`，列表跑完才 `apply(EXIT, &start_post_status)`。这样 `started`/`stopped` 的含义仍然是"启动时该做的事都做完了"，而不是"主进程退出了、启动命令还在后台跑"。等待期间 `start` 会看到 `STARTING`，依赖门控也照常等它。
- **oneshot 的启动命令失败**：`START_FAILED` 带真实退出码，单元进 `failed`，`Run=` 的退出码不再被当作成功回放。
- **simple / notify 的启动命令失败**：进程已经在跑，没法"反启动"，所以请求它停止（`hs_supervisor_stop()`），但**原因改写**成 `exec-failed`（`start_post_broke`，在 `after_stop()` 开头、`report_state()` 之前），并清掉 `stop_requested`——这次停止不是外面要求的，`Restart=on-failure` 应该看得到它是一个失败。若不改写，`status` 会显示 `term-request`，把"启动命令失败"读成"有人让它停"。
- **停止撞上还在跑的命令**：`hs_supervisor_stop()` 见到 `start_post_pid > 0` 就 `SIGKILL` 并置 `start_post_abandoned`，把列表标记为跑完；那个退出只清字段，不推进状态、不再拉起下一条。
- **启动预算覆盖它，包括 oneshot 自己的进程退出之后**：`on_reap()` 在评估退出事件前会清掉启动预算（服务自己的进程没了），但 oneshot 的启动其实还没结束——命令才是现在要等的东西。所以在 gates 分支里把**同一个预算剩下的部分**装回去（`hs_service_deadline_start_left()`，按 `started_ms` 已花掉的时间扣），不是新开一个：否则准备阶段的耗时会被悄悄续上。到点时 `on_start_deadline()` 的第三条分支认出 `start_post_pid`，先记一条 warn、`SIGKILL`、置 `start_post_abandoned` 并把列表标记跑完；那条退出只清标记，然后（`start_post_timeout`）跑 `after_stop()`——与主进程被杀后由 reap 收尾同一个顺序，重启不会和一条没人回收的命令重叠。
- **"建不出来"不等于"做完了"**：`hs_start_post_begin()` 返回三值——`1` 有命令在跑、`0` 没有命令或列表跑完、`<0` 一条也建不出来（fork/exec 失败）。调用方必须把负值交给 `hs_start_post_fail()`：oneshot 直接 `START_FAILED`（不把已经拿到的成功退出码回放成成功），simple/notify 走停止并记 `exec-failed`。列表中途某条建不出来同样按失败处理，不再被折叠成"列表自然结束"。
- **四条命令各有一个 pid 所有者**：`service_by_start_post_pid()` 是 `lookup.c` 里的第四个；`hs_supervisor_idle()` / `settled()` 也算上 `start_post_pid`。
- **不跑进程的单元**（`Ready=none`、`.socket`、`.timer`）加载期警告：没有执行者。
- **`hs_service_is_quiescent()` 数所有子进程**：`stopped` 只是状态机有了答案，不代表这个单元不拥有任何东西。`pre_pid`、`start_post_pid`、`stop_post_pid`、`stop_pid` 任一 >0 时，reload/unload 必须返回 `EBUSY`——否则换掉的配置会交给一个按旧列表启动的子进程去回收。
- **`on_reap()` 的分派搬到了 `reap-aux.c`**：`RunStop=`、`RunBefore=`、`RunStopPost=`、`RunAfter=` 四个非本体子进程各有各的答案，`supervise.c` 只留一句 `hs_reap_aux()`——顺带让那个文件从 693 行退回 653。

### 10.0.1 `RunBefore=`（在服务存在之前）

启动被拆成两半：`hs_exec_pre_step()` 一次只放一个准备命令出去（`svc->pre_pid`），`on_reap()` 认出它、按退出码决定"下一个 / 主进程 / 中止"，主进程那一半是 `hs_supervisor_spawn_main()`——`hs_supervisor_start()` 里原来从就绪通道到 fork 的那一段，原样搬出去，因为准备命令跑完之后要回到同一个入口，不能有第二份 fork 逻辑。

- **一次一个，按书写顺序**：`pre_done` 记到第几条，`pre_pid` 记活着的那个。并发的准备命令等于没有顺序，而没有顺序的 `RunBefore=` 和一堆 `Run=` 前缀命令没区别。
- **第一个非零就中止**：`START_FAILED` 带着真实的退出码/信号，`Run=` 一次也不跑，`Restart=` 看到的是"这一代根本没起来"。`pre_done` 归零，下一次 start 从第一条重来。
- **一个服务只有一个 deadline handle，但从不 re-arm**：启动预算与停止预算共用一个 timer，callback 却是两个（`on_start_deadline` / `on_stop_deadline`）。`hs_loop_timer_rearm()` 只换时刻、保住原来挂上去的 handler，所以"启动预算还没到就停止"会让停止超时被送进启动回调——它看见状态不是 `STARTING` 就返回，忽略 SIGTERM 的服务于是永远留在 `STOPPING`。`arm()` 因此每次先 `clear` 再新建：分配一次 timer 的代价，换"两个时钟不会悄悄对调反应"。
- **`Ready=spawn` 进 `STARTED` 就清掉启动预算**：预算是从 `Starting` 到"进程已经起来"的那段等待，服务跑起来之后它没有要等的东西了。留着它会让一个运行中的服务仍挂着一只启动时钟，停止时必须去顶掉它。
- **`TimeoutStartSec=` 覆盖准备阶段**：`hs_supervisor_start()` 在进入准备列表时就 arm 启动预算，`spawn_main()` 看到 `svc->deadline` 已存在就不再 arm（否则准备花掉的时间会被悄悄续上）。到点时 `svc->pid <= 0`，杀的是 `pre_pid`，不是并不存在的服务。
- **准备期间收到 stop**：`pid <= 0` 的停止分支发现 `pre_pid > 0`，`SIGKILL` 它并置 `pre_abandoned`——那个退出属于一次被放弃的启动，`on_reap()` 认出标记后只清字段，不推进状态、不再 spawn。一个"停完了"的单元背后不能还挂着我们自己的子进程。
- **不跑进程的单元不能有准备命令**：`Ready=none`、`.socket`、`.timer` 自己没有进程，`RunBefore=` 永远没有执行者。加载期给一条警告（和 `RunStop=` 一样），而不是在 `hs_supervisor_start()` 的分支里被静默跳过——写下来却不跑，等于骗人。
- **进程归属靠三个查找**（`src/service/lookup.c`）：`service_by_pid`（服务本体）、`service_by_stop_pid`（`RunStop=`）、`service_by_pre_pid`（`RunBefore=`）。一只 pid 只属于其中一个，`on_reap()` 按它们生命周期的顺序问，问不到才是"不是我们的"。

### 10.0.2 停止期间的退出：算不算"停住了"

状态机有两个"进程没了"的事件，选哪个就是这条记录的全部含义：`STOPPED` 说停止成功、原因就是这次请求；`EXIT` 说进程按自己的理由结束了，原因从退出状态推。只有三种退出算 `STOPPED`：

1. 退出码 0；
2. 被 `SIGTERM` 杀掉——那正是停止发的信号；
3. `TimeoutStopSec=` 到点、我们发了 `SIGKILL` 之后被 `SIGKILL` 杀掉。

其余一律 `EXIT`：非零退出、`SIGSEGV`、以及"不是我们发的" `SIGKILL`。这一条的价值全在记录上：把停止期间崩溃记成"干净停止"，失败就变成了一个不出声的退出。**故作安静不是礼貌，是丢信息。**

记录的第二个问题是**谁来读它**。原因和重启策略是两个不同的问题：原因回答"它怎么没的"，策略回答"要不要再起来"。早先只有前者，`Restart=on-failure` 于是把"收到 SIGTERM 后 exit 3"当成一次崩溃直接拉起来——`stop` 在 `RestartSec` 之后变成了一次 `restart`，管理器停不下来了。现在 `hs_supervisor_stop()` 置 `stop_requested`（只有一次真正的启动才会清它），`after_stop()` 在决定重启之前先问这一位：这次停止是有人要求的，那就到此为止。记录保持真实（仍然显示 failed），策略不再和请求争辩。停止期间由外部 `start` 排队的服务不受影响——`start_pending` 本来就是一个来自外面的请求，它有自己的标志位。

与此相关，`SIGKILL` 有两种来路，记录里必须分开。这里**只有一个字段**：`rt.stop_cause`，一个五值枚举（`none` / `request` / `dep-failed` / `watchdog` / `escalated` / `killed`），而不是过去那三个布尔（`watchdog_fired`、`stop_escalated`、`stop_overdue`）。三个布尔能拼出八种组合，其中五种不存在，但没有一行代码能证明哪五种不存在；一个枚举的每一个值都必须有人写下它是什么意思。

- `escalated`：`TimeoutStopSec=` 用完了，我们才发的 `SIGKILL`；
- `killed`：没有预算到期，我们**决定**动手（强制关机、立即下电）。

只有 `escalated` 记 `timed-out`。`killed` 记 `stop-requested`——否则每次正常下电都会在状态里留下一个超时单元，`status` 从此不可信。这条区分正是把三个布尔合成一个枚举时最容易丢掉的东西，`tests/integration/power.sh` 第 4 节（"立即信号"）就是它的看门人：那次回归把 `killed` 误记成 `timed-out`，管理器于是以一个失败码退出。

强度顺序是固定的，写成一行就够读：`watchdog` > `escalated` > `killed`/`request`/`dep-failed`。升级不覆盖 `watchdog`——watchdog 停止的 `SIGKILL` 是执行手段，不是第二个原因。

"干净"的第三种来源是单元自己说的。`SuccessExitStatus=` 在默认集合（exit 0、`SIGTERM`、我们自己发的 `SIGKILL`）之上追加退出码与信号名；命中的非零状态在 reap 处就被改写成 `exit 0`，因为之后每个问题——算不算失败、`on-failure` 要不要重启、oneshot 算不算做完——问的都是同一件事，答案必须在**一个地方**给出。改写不是静默的：日志先写一行 `ended on status 3, named clean by SuccessExitStatus=`，记录里能看到原来的码。

`RestartPreventExitStatus=` 走另一条路：它不改变记录（`exit 3` 仍然是失败），只在**这次退出**上置一位（`hs_svc_status.prevented`，跟着 status 走，不挂在单元上），`hs_state_restart_decision()` 在读 `Restart=` 之前先看它。区别是语义上的——`SuccessExitStatus=` 说"这不是失败"，`RestartPreventExitStatus=` 说"这是失败，但别再起来了"，后者对应一次正常的、有意的自毁。

两个集合都存成位图（退出码 0..255，信号 1..64），所以 `RestartPreventExitStatus=3` 的重启判定是一次移位。信号可以写 `SIGSEGV` 或 `SEGV`，实时信号可以写 `RTMIN+3`——用偏移而不是数字，因为 glibc 与 musl 的 `SIGRTMIN` 不是同一个数。

`RestartForceExitStatus=` 是同一个位图的第三份拷贝，方向相反：它置同一次退出的 `forced` 位，在 `hs_state_restart_decision()` 里把这次结束**读成失败**，于是 `Restart=on-failure` 会把它拉回来。典型用途是"用 `exit 0` 报错"的服务——它只有这一个状态码可用。三条边界是刻意的：`Restart=no` 仍然赢（一个会推翻 `never` 的管理器，从此不能从文件读出行为），`RestartLimit=` 仍然生效（每次都出现的强制状态就是崩溃循环），两套集合都点名同一个状态时 **prevent 赢**（写矛盾文件的单元应该停下，而不是起来）。两个位都在 reap 处、从原始 wait status 读出，因此 `SuccessExitStatus=` 把状态改写成 `exit 0` 之后依然算数——问的是"单元说了什么"，不是"记录现在读起来像什么"。

`KillSignal=` 决定停止第一步发哪个信号（默认 `SIGTERM`）。它不是"更礼貌的 SIGKILL"：升级到 `SIGKILL` 的那一步永远不可配置，否则一个写错的值就能让 `stop` 变成一次无限等待。信号名与前面两个集合共用同一个解析器，`SIGQUIT` 与 `QUIT`、`RTMIN+3` 都可以。`stop_event()` 认的信号也换成它——被单元自己选定的停止信号杀死，仍然是"停止按它说的做到了"，记录里不该出现 `terminated-by-signal`。`KillSignal=SIGKILL` 与 `SIGSTOP` 合法但各给一条 WARN：前者让进程没有收尾机会，后者根本不会退出，每次停止都要走完 `TimeoutStopSec=`。

`KillMode=` 决定一次 stop 打到谁：`process`（默认，dinit 的语义，只打本管理器起的那个进程）、`control-group`（打它领着的进程组）、`mixed`（第一步只打主进程，到点才整组）、`none`（第一步什么都不发，到点才整组）。这里的 control group 有两层，取决于机器给不给：给了 cgroup 就是**这个服务的 cgroup**（子树），没给就是**它领着的进程组**。差别不藏——`setsid()` 能逃出进程组、逃不出 cgroup，所以只有前一种情况这句承诺是完整的；后一种是机制的诚实边界，不是假装。只有非 `process` 的单元才 `setpgid`，因此默认行为一字未改；父子两边各设一次，把 exec 之前的那个窗口也关掉。`KillMode=none` 又没有 `RunStop=` 时给一条 WARN：那样的停止每次都要花完 `TimeoutStopSec=` 才落到 SIGKILL。

**每个服务一个 cgroup**（`src/service/cgroup.c`，路径 `/sys/fs/cgroup/helmsman.slice/<unit>`）：`hs_scope` 早就有建目录、写 `cgroup.procs`、`cgroup.kill`、读 `cgroup.events` 的原语（S5.4 的 `helmsman.scope` 用的就是它），这里加的是策略，不是第二套机制。

**目录名是转写，不是改写，而且必须可逆。** 单元名来自文件名，除了 `/` 和空白几乎什么字节都能有，直接当目录名不行；但"非法字节一律换成 `_`"会让 `a:b` 和 `a*b` 落到同一个目录里，两个服务共享一个 `cgroup.kill`——那是这份文件唯一不能接受的错。所以保留 `[A-Za-z0-9._@-]`，其余字节写成 `%` 加两位十六进制，`%` 自己也编码（否则转义可被伪造）。转写后放不下就给这条单元**不给作用域**并说一句，绝不截断：截断只是换一种方式的碰撞。

**两代不共用目录，靠两条规矩合起来守。** 一是 `mkdir` 回来 `EEXIST` 时先问内核：`cgroup.events` 说 `populated 0` 才可以采用（空的旧目录不带着任何一代进程，复用无妨，也让路径稳定）；说有人在里面就**拒绝采用**，换下一个名字 `<leaf>.1`、`.2`……并在日志里点名那个旧目录——把上一代的残留混进新一代，结果是新服务的一次停止会顺手杀掉旧一代的遗留进程，而旧残留又会被当成新服务的一部分。二是释放收不干净时保留目录（见下），两条合起来才保证"两代不共用目录"这句在失败路径上也成立。四个名字都用完仍被占着，就不给作用域并 WARN。

**这条取舍有代价，写在这里而不是只留在代码注释里**：`KillMode=process` 的单元停止时不强杀（那是单元自己说的"外面这些是我的事"），于是每停一次就留一个目录，`<leaf>`、`.1`、`.2`、`.3` 会被这些"我没杀、也不该杀"的目录吃掉，第五次启动起没有作用域、每次启动一声 WARN。宁可失去作用域，也不把两代混进一个目录：混进去的后果是别人的进程被自己的停止杀掉。

**`helmsman.slice` 是自己建的，不指望别人。** 裸机上 helmsman 就是 PID 1，没有运行时在它上面替它委派目录；父目录不存在时如果只说一句"这台机器没有这个能力"，这个功能就只存在于源码里、在它真正要服务的机器上从不生效——正是它想消灭的那条降级。所以 `setup()` 里先 `mkdir` 这个 slice（`EEXIST` 算成功，`EROFS`、`EACCES` 照旧降级），`hs_cgroup_available()` 问的也是"装着这个 slice 的那层目录能不能建东西"，而不是"slice 现在在不在"。

加入点在**子进程 fork 之后的第一件事**：`hs_scope_join_path()` 写自己的 pid。三个理由，每一个都要求它排在最前——它需要的是子进程正要交出的那份特权（`User=` 之后写就 `EPERM`）；此后的 fork 自动继承，所以没有"搬之前它已经 fork 了"的窗口；而 `chdir`、重定向、`setgroups` 都还没有发生，失败也不会留下半截状态。写失败**不**让启动失败，但也不许被当成没发生。子进程那次写管理器看不见，所以 `cg_on` 为真这句话本身不足以证明目录里真有这一代：`cg_on` 为真、目录是空的，停止时 `whole()` 对着空子树发信号、`cgroup.kill` 写下去什么也没发生，而服务还在跑——管理器认为自己已经把它请走了。

**这句话在真正发信号的那一刻核对，不在 fork 回来之后核对。** 判据是"目录里的 pid 列表有没有它"（`whole()` 里的 `holds()`），一次一代：查不到就置 `cg_miss`、WARN 一句"这个服务的停止只到进程组"，此后这一代整棵树都退回进程组，`cg_miss` 让 WARN 只出现一次。之所以不在 fork 回来时查：那一刻"从来没加入"和"已经退出了"看起来一模一样——`Ready=exit` 跑 `/bin/true`、启动即失败的 simple 服务，都已经不在列表里了——把后者判成加入失败，就会给一个已经结束的服务发警告、并撤掉一个本来好好的作用域。信号前那一次不一样：那时进程还活着，不在列表里的解释只有一种。代价是每次停止多读一次列表，换来的是这条判据只在它有意义的时候发声。

释放只有一个口：`hs_service_after_stop()` 里的 `hs_cgroup_unit_release()`。它绕不过去——干净退出、崩溃、启动失败、被请求停止，四条路都到这里；重启也一样，旧目录先清、新一代再建，所以两代进程不会共用一个目录。先按本单元的 `KillMode=` 收尸（`control-group`/`mixed` 优先用 `cgroup.kill`，没有它才逐个 pid），再 `rmdir`；**收不干净就留着目录并 WARN**，报出还剩几个、留在哪——把目录删掉等于把证据删掉。

`cgroup.kill` 是投递，不是事实：写进去只是把 SIGKILL 交给内核，任务要等到下一次被调度才离开，紧跟着读 `cgroup.events` 会得到 `populated 1`——那是一个正在死掉的子树，不是留下来的进程。所以杀掉之后有界地等：5 ms 一次、20 次，等到它空下来再判。这个等待是同步的、在主循环里：每个被释放的作用域最多挡住循环 100 ms，多个一起释放会依次排队。

**它不属于"停止超时之后的附加成本"**，那条解释只覆盖四条结束路径里的一条。释放挂在 `hs_service_after_stop()` 上，请求停止、崩溃、正常退出、启动失败都从这里过，所以成本要按它自己的形状说：**只在有东西可等的时候才付**。空作用域第一次读就是空的，直接返回、一次也不睡——正常退出、启动失败这类常见情形没有可测的延迟；整整 100 ms 只花在"子树里还有刚被 SIGKILL 的进程"这一种情形，而那些进程本来就得离开，目录才可能被删掉。换来的是"不等"真的不是零成本：不等就是现在 `rmdir` 拿到 `EBUSY`，然后留下一个再也没人看的目录。想把这 100 ms 从循环里挪走（定时器重试释放、`cgroup.events` 的 poll）是正当的，代价是释放路径上多一个状态机，而那里出错恰好就是留下那个没人看的目录。

不按"是哪条路径进来的"分开处理，也是刻意的：谁结束了服务，不改变"子树里还有没有人"这个事实，判断该由事实做，不由来路做。而"读不到列表"是第三种答案，不是"还剩一个"：早先把 `hs_scope_pids()` 的失败折成 `return 1`，日志就会打出 `1 process(es) outlived the stop`——一个由 errno 编出来的数字，把读日志的人指错方向。现在三条答案分开：0 干净、`n` 还剩几个、-1 读不到（WARN 说"读不到，目录留着，停止可能没到齐"）。`KillMode=process`/`none` 的单元不强杀（那是单元自己说的"外面这些是我的事"），只报告。

`RunStop=` 与 `RunReload=` 不进这个 cgroup：它们是管理器自己的手，一个马上要被 `cgroup.kill` 清空的目录里不该握着停止命令。`RunBefore=` 与 `RunAfter=` 进，与主进程同命。

不可用时**整条链路退化成进程组**，一行 NOTICE 说明，不报错也不影响任何单元：容器没委派就是 `EROFS`，老内核没有 `cgroup.kill`（`have_kill` 为假，降级成 pid 列表），父目录不存在就是"这台机器没有这个能力"。集成测试 `cgroup-scope.sh` 用 `HELMSMAN_CGROUP_ROOT` 指到一个普通目录来跑管理器的这一半（slice 不存在时自己建出来、建目录、子进程写入自己的 pid、释放时读 `cgroup.events` 再决定删不删、`populated` 在 20 ms 后才归零时**等**而不是报残留、`cgroup.procs` 读不了时说"读不到"而不是"还剩一个"、跑完就退出的 oneshot 不被当成加入失败、旧目录非空时换名、写入失败时降级、两个只差一个字节的单元名各得一个目录）；内核那一半——写 `cgroup.procs` 真的搬动进程——本机 `/sys/fs/cgroup` 是只读挂载，做不了，也不在这条测试的宣称范围里。

组信号有一条回退：`setpgid()` 没成功时那个组根本不存在，`kill(-pid)` 得到 `ESRCH`，于是退回只打主进程。这条回退的判断必须先看 `ESRCH` 原值——早期实现里 `one()` 已经把 `ESRCH` 折成"成功"，回退分支永远走不到，`control-group` 的单元会在一次失败的 `setpgid` 之后变成"停止什么都没发生"。单测用**没有**自己建组的孩子覆盖这条路径：它和测试进程同组，`-pid` 不存在，只有回退能把它杀掉。

六个资源键（`LimitNOFILE=` / `LimitNPROC=` / `LimitCORE=` / `LimitAS=` / `LimitMEMLOCK=` / `LimitSTACK=`）走同一张表（`src/service/rlimit.c`），一个键是表里一行加字段表里一行，别处不改。每个键同时设 soft 与 hard 两个值，因为只改 soft 等于让程序自己把它改回去。它在 `chdir()` 之后、降权之前执行：提高硬上限用的是子进程正要交出的那份特权，晚一步就只能失败。`-1` 表示"这个键没写"，`infinity` 是单独的标记（在 `setrlimit` 时才变成 `RLIM_INFINITY`），而 `0` 是真实的值——`LimitCORE=0` 就是"不要 core 文件"，这个家族最常见的一句。值超过管理器当前硬上限时给一条 WARN，但只警告不拒绝：带特权的启动确实能设上去，同一个文件在另一台机器上就只是普通失败。集成测试用 `tests/helpers/limit-show.c` 读回内核里的数字，不用 shell 的 `ulimit`——dash 没有 `-u`，busybox 的选项又是另一套。

`User=` / `Group=` 在 fork 之后、exec 之前生效：先 `chdir(WorkingDirectory=)`，再 `setgroups` → `setgid` → `setuid`。顺序是被逼出来的——工作目录可能只有管理器进得去，而降权之后每一次"再退一步"的调用都会 `EPERM`。`setuid` 之后还要再试一次 `setuid(0)`，成功就说明身份没丢掉，宁可让这次启动失败也不能让程序以 root 跑而单元文件写着别人。只写 `User=` 时用它 passwd 项里的主组（保留管理器的 gid 等于半截 root）；只写 `Group=` 时清空补充组。`HOME=` / `USER=` / `LOGNAME=` / `SHELL=` / `UID=` / `GID=` 由 `ExportPasswdVars=`（默认开）这一层注入，位置在管理器环境与单元 `Environment=` 之间，后者是最后一句话：单元自己写的值赢。六项一起注入，不是三项：程序用 `$UID` 判断自己是不是特权身份、用 `$SHELL` 找登录壳，看见管理器的值等于看见别人的身份。`SHELL=` 只在 passwd 项真有壳时导出——服务账号的壳常常是空的，空值是一句 passwd 项没做过的话，编一个默认壳等于替它挑一个；没有壳可报时**继承来的 `SHELL=` 会被删掉**而不是留着，管理器的壳是 root 的壳，留着等于让程序以为自己有一个不属于它的登录壳。`UID=` / `GID=` 是十进制数字，数字 id 没有 passwd 项时这两项就是唯二的真话。`ExportPasswdVars=no` 是整层不注入，不是注入一半：给"这一代要管理器原样的环境"留一个出口，而不是留一个只剩 HOME 的半个身份。所有解析都在父进程完成，`User=` 找不到人是"这次启动失败"，不是"以管理器身份凑合跑"。`SupplementaryGroups=`、`DynamicUser=`、`User=-` 的"缺失即跳过"都不做——它们各自是一套新规则，不是这个键的一半。

数字 id 没有 passwd 项时，`name` 留空，不是把数字串当名字。两者在日志里看起来差不多，在 `initgroups()` 里是两个世界：它查的是**名字**，而 NSS 里真有可能存在一个恰好叫 `1234` 的账户，那份补充组不属于这个服务。留空即走 `setgroups(0, NULL)`，环境里的 `USER=` / `LOGNAME=` 用数字——它们是标签，不是查询。`HOME=` 取 `/`，因为没有条目可读，编一条路径更糟。

查询的返回值必须分成三种，而不是两种：找到了、数据库里没有、数据库答不上来。只有第二种可以变成裸数字身份；把 `EIO`、`ENOMEM`、或者"一直 `ERANGE` 到 64 KiB 上限"读成"没有这个用户"，结果是给服务一个 `gid` 等于 `uid` 的身份、清空的补充组和 `HOME=/`——一次 NSS 故障就会悄悄换掉服务的身份，而且事后看不出来。所以三个查询只剩 `rc == 0 && !hit` 算不存在，其余把错误原样带出去，启动失败并写清楚是哪一种。三种情况要能测，NSS 调用就被收进一个可替换的结构（`hs_nss_ops`）：四个发行版上造不出一个会返回 `EIO` 的后端，而这条分支恰恰是绝不能静默走进去的那条。

NSS 查询的缓冲区会按 `ERANGE` 翻倍（上限 64 KiB），不是固定 4096：`/etc/passwd` 塞得下，SSSD 或 LDAP 的条目不一定。`name` / `home` 拷贝时检查长度，超了是 `-ENAMETOOLONG` 加一行错误，不是截断——一个被截断的 `HOME` 是让服务跑进一个不存在的目录，一个被截断的用户名是**另一个账户**。

`Nice=` 与 `OOMScoreAdjust=` 是进程自己的两个数字，和 `Limit*` 一样在 fork 之后、exec 之前写进内核，但比它们更依赖时序：负的 nice 和负的 `oom_score_adj` 都要求一份子进程正要交出的特权，所以两者都在 `hs_cred_apply()` **之前**。`oom_score_adj` 不是继承来的限制，是这个进程在 `/proc/self/oom_score_adj` 里的自己的条目，只能由它自己写。越界的值截断到内核范围（nice −20..19、oom −1000..1000）并给一条 WARN，而不是拒绝：`Nice=99` 的意思清楚，就是"尽可能低"，让整个单元因为一个可以照做的值不加载是过度执法；值超出解析器能表示的范围（±1000000）才是加载错误。真正设不上时（没有 `CAP_SYS_NICE` / `CAP_SYS_RESOURCE`）是**这次启动失败**，不是静默降级——单元要了一个调度位置却没拿到，比不启动更糟。`CPUSchedulingPolicy=` / `Priority=` 不做：实时调度在容器里基本拿不到，写了也是一条永远 WARN 的键。

`UMask=` 是服务自己创建文件的掩码，在 fork 之后、exec 之前设一次：它属于进程，不属于 exec，所以 `RunBefore=` 与主进程创建的文件都按它来。没写时不动管理器的掩码——"单元没提"就是"跟着管理者走"，而不是把它强制回 0022。`0000` 是合法的掩码（"程序要什么模式就给什么"），所以"没写"用 `0xFFFFFFFF` 标记，而不是零；这和 `LimitCORE=0` 是同一个坑的第二次。

### 10.0.2 启动预算：`TimeoutStartSec=`

`TimeoutStartSec=` 是**这个状态的预算，不是某种形态的预算**：凡是停在 `starting` 的单元都有一条，无论它在等什么——`oneshot` 等自己退出、`notify` 等 `READY=1`、`pid` 等 pid 文件出现、任何形态等自己的 `RunBefore=`/`RunAfter=` 命令跑完。`spawn` 一旦 `execve` 成功就 `started`，`none` 不起进程，两者本来就没有"还在启动"的窗口，所以也谈不上预算。

这个字段是**三态**，因为"没写"和"写了 0"是两个答案：没写 = 默认 90 秒（systemd 的默认启动预算），写了 `0` = 不设上限，写数字 = 那个数字。早先的实现把"没写"折进 `0`，再给 `Ready=pid` 单独补一个 90 秒，结果一个刚写了 `TimeoutStartSec=0` 的 forking 单元仍然被 90 秒砍掉——作者说的话被代码否掉了。现在只有一个数、一处 `hs_service_start_budget_ms()`，形态没有资格改写它。

到点的动作是**先记账再动手**：`STARTING → STOPPED/timed-out`，然后 `SIGKILL`。顺序不能反——状态机必须对即将到来的那个退出预先有答案，否则 reap 只能按信号推原因，超时这件事就被抹掉了。选择 `SIGKILL` 而不是先 `SIGTERM` 再等：刚刚用完的就是这个服务自己的预算，再给一段宽限等于凭空发明第二个超时。reap 到这条退出时用 `start_timeout_reap` 跳过状态事件（状态已经有了答案），只把退出状态补进记录（日志因此能显示 `signal 9`），再走一次 `after_stop()` 让 `Restart=` 照常裁决。

### 10.0.3 五个子进程，五个所有者

一个服务在生命周期里最多能同时拥有五个子进程，它们的区别不是实现细节，而是"这个单元现在是什么"的一部分。每一个都必须有：建立点、reap 分派、停止时的处置、预算、以及强制关机时的处置。

| 进程 | 建立 | reuse/reap | 停止时 | 预算 | 强制关机 |
| --- | --- | --- | --- | --- | --- |
| 服务本体 `pid` | `spawn_main()` | `on_reap()` 主分支 | `SIGTERM` → 升级 `SIGKILL` | `TimeoutStopSec=` | `SIGKILL` |
| `RunStop=` `stop_pid` | `begin_stop()` | `hs_reap_aux()` | 已在进行，只记一次 | `on_stop_deadline`（与 SIGTERM 等待共用同一个总量） | `SIGKILL` |
| `RunBefore=` `pre_pid` | `hs_exec_pre_step()` | `hs_reap_aux()` | `SIGKILL` + `pre_abandoned` | 启动预算 | `SIGKILL` + 标记 |
| `RunAfter=` `start_post_pid` | `hs_start_post_begin()` | `hs_reap_aux()` | `SIGKILL` + `start_post_abandoned` | 启动预算（oneshot 用剩余部分） | `SIGKILL` + 标记 |
| `RunStopPost=` `stop_post_pid` | `hs_stop_post_begin()` | `hs_reap_aux()` | 不打断（属上一代，清理应做完） | 同一窗口的剩余（`stop_post_budget_ms`） | `SIGKILL` + 标记 |

服务本体的那个子进程，从 `fork` 到 `exec` 之间还要按固定顺序做四件事，顺序本身就是语义：

`chdir(WorkingDirectory=)` → `umask(UMask=)` → `setrlimit(Limit*)` → `setpriority(Nice=)` 与 `/proc/self/oom_score_adj` → `setgroups` / `setgid` / `setuid` → `execv`。

前两步要在降权**之前**：工作目录可能只有管理者进得去，而掩码必须在服务创建任何文件之前就位；后两步也要在降权之前，因为负的 nice 与负的 `oom_score_adj` 要的正是子进程马上要交出去的那份特权。倒过来写不会报错，只会让每一次"降权到 nobody 却写了 `Nice=-5`"的启动在 `EPERM` 上失败——distro 的八个格子里，这个顺序是第一版测试唯一没有预料到的事。

**第六类子进程不属于任何服务：`hs_helper` 的那个。** `include/helmsman/helper.h` 把一次可能阻塞的调用放进子进程，答案走管道——不是退出状态，因为 `EPERM` 与 `ENOTSUP` 的区别塞不进八位，而那个区别正是挂载为什么失败的全部内容。它**不注册 fd**：答案由已有的 SIGCHLD 带来，`hs_reap_aux()` 的最后一行认领它，所以一个卡在 `mount(2)` 里的子进程只占表里一格，管理器照常转、照常响应 `stop` 和信号。没有答案（段错误、被启动截止 `SIGKILL`）记 `-EIO`——"没说话"不等于"`mount(2)` 说不行"。表满八个是 `-EAGAIN`，这不是调参位而是"同时八个在飞说明有事不对"。子进程 `_exit` 而不是 `exit`：它是管理器地址空间的副本，不能让 atexit 和 stdio 缓冲跑第二遍。

**它不继承管理器的描述符。** 这里没有 `exec`，所以 `FD_CLOEXEC` 一次也不会生效——子进程默认拿着控制监听 socket、每个客户端连接、每个服务的输出管道。一个卡在 `mount(2)` 里一分钟的 helper 就会把这些全部多留一分钟，并且在管理器自己退出之后继续持有它们。所以子进程在做任何事之前先按 `/proc/self/fd` 关掉除结果管道之外的一切；`/proc` 读不到时退回关 3–255（管理器自己的 fd 都落在这个范围）。`test-helper` 的 `no-inherited-fds` 用"父进程打开的 fd 在子进程里必须是 `EBADF`"钉住它：不关的话，`fcntl()` 会成功，测试红。

**接线是怎么接的。** `.mount` 的 start/stop 现在把 `mount(2)`/`umount2(2)` 交给这个子进程：`hs_mount_unit_prepare()` 在父进程里做完（adopt 比对、建挂载点之前的所有判断），子进程只跑 `hs_mount_unit_call()`，`hs_helper_claim()` 在 SIGCHLD 路径上把 errno 读回来交给 `hs_mount_unit_finish()`。

**对外同步，对内异步**——这条契约是用户定的，两个方向都要成立：

- 对外：`helmsmanctl start/stop x.mount` 仍然等到 `mounted`/`unmounted` 或 `failed <reason>`。客户端因此在线的期间一直持有连接，`emit_reply()` 本来就读到 `DONE`/`FAILED` 才返回，所以挂起应答在客户端侧零成本。
- 对内：PID 1 在请求进入后立刻回到循环，`mounting` 成为真实可观察的状态（另一个客户端 `status` 能读到），epoll、SIGCHLD、stop、watchdog 全都继续工作。
- 客户端断开不取消挂载：只清 `hs_control` 里那条挂起表项——那张表是"谁还欠一个答复"，不是"谁拥有这次挂载"。取消必须是显式 `stop`。
- 语义边界：start 请求本来就为真时（`-EALREADY`），父进程 `mount_helper != NULL` 说明子进程正在问内核，此时回 `-EINPROGRESS` 而不是 `0`——"正在挂"不等于"已经挂上"，说 `0` 就是提前交答案。
- 不新增"已开始"这类中间成功语义：协议里仍然只有 `DONE`/`FAILED`。`--wait`/`--no-wait` 是以后的 CLI 扩展，不靠现在改协议腾地方。

`restart` 对 `.mount` 是两次等待：卸载落定后才发下一次 start，同一条连接、同一个请求号。

三条由这张表直接读出来的规则：

- **`idle` / `settled` / `quiescent` 数全部五个**。少一个，管理器就会在自己的子进程还活着时退出（`settled`）、或把换掉的配置交给按旧列表启动的子进程去回收（`quiescent`）。这三处都曾经各漏过一次。
- **强制关机必须杀全部五个**，且顺序是"先标记跑完、再 `SIGKILL`"：标记让随后的 reap 只清字段，不推进状态、不再拉起下一条——关机路径上不存在"下一个"。
- **停止预算是总量，不是每一步的宽限**。`stop_started_ms` 在进入停止时记一次，`hs_service_deadline_stop()` 装的永远是**剩余**（`stop_left_ms()`，至少 1ms）。所以 `RunStop=` 用掉 3 秒、`TimeoutStopSec=3s` 的单元不会在主进程上再拿 3 秒——它拿到的剩余是 0，也就是 `SIGKILL`。systemd 用 `deactivating` 起算的窗口做同一件事；早先按步骤各给一轮的实现，最坏情况是配置值的两倍，而作者写下的数字是他愿意等这个单元的总时长。窗口的**最后一步是 `RunStopPost=`**：`hs_stop_post_begin()` 把剩余部分存进 `stop_post_budget_ms`，几条清理命令共用它（每条都按同一个上限装，不在命令之间续期）。自然退出（没有停止请求在前）时 `after_stop()` 把起点定在当下——一次崩溃也要有一个"多久之内必须收干净"的数字，而它不来自任何人的 `stop`。
- **`TimeoutStopSec=0` 是"不设上限"，不是"立刻"**。与 `TimeoutStartSec=0` 同一个读法；缺这一条检查时，0 会被当成 0 毫秒装进定时器，关闭脚本还没跑就被杀、主进程也没收到过 `SIGTERM` 就被记成升级。

### 10.0.4 模板与实例：`Accept=yes`

`Accept=yes` 的 socket 不把连接交给"一个服务"，而是每来一个连接造一个服务。这需要两种新的东西：一个**模板单元**（`foo@.service`）和**实例**（`foo@1.service`）。

**模板不是服务。** 加载期看到 `@` 与后缀之间没有字符（`hs_unit_name_is_template()`），就把它存进 supervisor 的模板表（上限 8 个），不建 `hs_service`：它不参与 `AtBoot=`、不在 `list` 里、没有 `pid`、没有依赖边。理由很简单——模板的 `Run=` 里通常什么都没有（`cat`、`sshd -i`），启动它没有意义；它的存在只是给实例提供一份配置。

**实例是克隆出来的。** `hs_supervisor_instantiate()` 取模板的 `hs_service_config`、深拷贝（`hs_service_config_clone()`）、把名字改成 `foo@N.service`（`next_instance_id` 单调递增，不复用刚结束的号）、挂上连接 fd、`auto_start=false`、`is_instance=true`，然后走 `hs_supervisor_start()`。克隆必须深：模板活到每个实例之后，且可能在实例运行期间被 reload，共享字符串就是共享生命周期。

**这里踩过一个 C 的坑**：`hs_cmdline_split()` 把 argv 放在一块 buf 里、参数之间只有 `\0`，`argv[i]` 都指向 buf 内部。`strdup(src->buf)` 到第一个 `\0` 就停——`argv[0]` 之外全部丢失，`argv[1]` 指向空串。现象是 `sh -c '...'` 报 `exit 2`（`-c` 之后没有脚本）。正确的长度是"到最后一个 argv 的末尾"，见 `clone_cmd()`。

**连接 fd 的所有权**走三步：子进程在 `child_redirect()` 之后把 fd `dup2` 到 0 和 1，关掉 >2 的副本；父进程在 spawn 返回后立刻 `close()` 并置 `-1`。父进程若留一份，实例退出后连接仍被管理器攥着，客户端永远等不到 EOF。实例不继承 listener（`nlisten = 0`）——它已经有一个对象了，再给一个只会让它去 accept 没人请它接的连接。

**`MaxConnections=` 是背压，不是拒绝。** 达到上限时 `on_acceptable()` 把 listener 从事件循环里摘掉（`disarm`），连接留在内核 backlog 里；实例退出时 `hs_socket_rearm()` 重新 `arm`，backlog 里的下一个被 accept。默认 24，`0` 表示不限。这样"太忙"表现为延迟，而不是 `ECONNREFUSED`。

**默认 24 不是随便挑的**：`HS_SUPERVISOR_MAX_SERVICES` 是 32，而 `sup->services[]` 是**一个**数组，磁盘上读来的单元、pull-in 拉进来的单元、Accept= 连接生出来的实例都住在这里（§7.5）。连接把它填满的后果不是"再开一个连接排队"，而是 `load` 与 pull-in 同时得到 `too many units`——包括某次 start 正需要的那个依赖，而它没有任何地方可以等。所以 `HS_SUPERVISOR_UNIT_RESERVE` = 8：连接最多占 24 个槽位，剩下 8 个只给加载和 pull-in。槽位满了之后 `hs_supervisor_instantiate()` 打一条 ERR 说明"24 个实例占着表，32 个槽位里 8 个留给单元"，`on_acceptable()` 打一条 INFO 说明 listener 为什么被摘下来；`tests/integration/slots.sh` 用 40 个并发连接把这条路走一遍，并断言此时 `load` 仍然成功。`MaxConnections=` 写得比 24 大只是警告，因为真正的上限是数组，不是那个数字。

**实例不重启、不带依赖门控**（当前实现）：连接断了就是断了，重启一个没有客户端的实例只是在空转；依赖（`Gate=`/`Order=after `）是"这一个单元要启动"的语义，而实例的启动理由是"有一个连接已经到了"，两者冲突时后者更硬。这两条都可以再讨论，但代码里必须只有一种行为。

### 10.0.5 `Stay=`：没有进程的 active

一个 `Ready=exit` 跑完就结束，除非它做的事需要被"记住"：挂一个文件系统、写一个标记、改一次内核参数。`Stay=yes` 把这种单元在成功退出后放进 `started`，`pid` 为 `-1`——**active 不等于有进程**，这是本实现里唯一一个这样的状态。

四条由它直接引出的规则：

- **只有成功才留**。`hs_oneshot_done()` 是唯一的判定点：`exit 0` 且未被信号杀死才 `HS_EV_STARTED`，其余照旧走 `HS_EV_EXIT`（stopped / failed）。"它留着了"永远不能把一个失败变成成功。
- **stop 仍然要跑 `RunStop=`**。`hs_supervisor_stop()` 在 `pid <= 0` 的分支里，只有"进入本次 stop 前是 `STARTED`"（`was_started`）才 spawn 关闭命令；一个从没起来过的单元没有东西可撤。命令退出后由 `reap-aux.c` 的 `on_stop_command_done()` 落 `HS_EV_STOPPED` 并 `after_stop()`——这是那条分支里 `pid <= 0` 唯一还能发生的情形。
- **强制关机不用特殊处理**：`stop_all_force()` 本来就有"`pid <= 0 && stop_pid <= 0 && STOPPING` → `STOPPED`"的补齐，语义正好。
- **`idle` 数的是状态，不是进程**：`hs_supervisor_idle()` 里 `state != STOPPED` 就返回 false，所以一个留着的单元会挡住 `quit_when_idle`（它确实还在"工作"）；而 `settled`（`--once`）只看 `STARTING/STOPPING` 与所有子进程，留着的单元不挡——"启动都完成了"是它的本意。

- **stop 到了之后，`exit 0` 不许把它变成 `started`**。停止请求先落进 `STOPPING`、进程在 0.5 秒后才正常退出，是真实时序：此时 `HS_EV_STARTED` 在 `STOPPING` 上是非法的，而 `hs_oneshot_done()` 若忽略返回值就会广播一个 `started` 然后返回，单元停在 `STOPPING`——没有子进程可等，`stop` 预算之外没有任何东西会推进它。所以它在 apply 失败时返回错误，`on_reap()` 接着按 `stop_event()` 处理这次退出，也就是一次干净的停止。
- **关闭命令的预算用完之后，停止仍然要闭合**。回收到 `RunStop=` 的退出通常是收尾的那一步（`on_stop_command_done()` 的 `pid <= 0` 分支），但如果 SIGKILL 之后 reap 迟迟不到，`on_stop_deadline()` 自己落 `HS_EV_STOP_TIMEOUT` 并 `after_stop()`：一个没有主进程的单元没有任何人会被 reap 来推进，等一个永远不会到的退出就是把自己挂死。两条路径互相备份，后到的那个看到状态已不是 `STOPPING` 就安静返回。

**同一个坑的第二次机会**：`Stay=` 与 `Ready=spawn` 一起写是常见的笔误（systemd 允许，语义是"进程退出后单元还 active"，但那几乎总是错）。这里加载期给一条警告而不是错误：单元仍然可用，只是它永远到不了那个状态。

### 10.0.6 `RunReload=`：让服务重新读配置，而不是把重启换个说法

`helmsmanctl reload <unit>` 跑的是单元自己的 `RunReload=`，进程不动、状态不动。三条边界值得写下来：

- **它的退出不决定状态**。`hs_reload_exit()` 只记一条消息：成功是 `reloaded`，非零是 `RunReload exited (N)`，被信号是 `killed by signal N`。一个 reload 失败的服务仍然是 `started`——它本来就在跑，失败的是"重新读配置"这件事，不是"还在不在"。把它记成失败等于强迫所有 reload 都写成 `|| true`。
- **只有 `STARTED` 可以 reload**。`-EBUSY`（"not running"）比"命令跑在一个没有进程的单元上"诚实；没有 `RunReload=` 时 `-EOPNOTSUPP`（"no RunReload="），而不是悄悄 `SIGHUP`——信号是作者的选择，不是我们的默认。
- **一次一个**。`reload_pid > 0` 时第二次请求得到 `-EALREADY`；两条命令并发改同一批配置是作者没要求过的竞态。它是我们自己的子进程，所以 `idle`/`settled`/`quiescent` 都数它；强制关机直接 `SIGKILL` 并置 `reload_abandoned`，让那条退出只清字段、不写一条会让人以为出事的 WARN。
- **`reload` 无参数仍是重读单元目录**，这是同一个动词原来的含义；有参数才指向一个单元，与 `systemctl reload` 的直觉一致，也不破坏旧脚本。

### 10.0.7 `RuntimeDirectory=` / `StateDirectory=`：目录归管理者负责

服务需要 `/run/foo` 才能把 socket 放进去，于是每个 unit 文件里都长出一行 `RunBefore=/usr/bin/install -d -m 0755 /run/foo`。这一行的每一部分都由管理者本来就知道：名字、模式、什么时候该存在、什么时候该消失。所以把它变成一个键。

- **创建在 `RunBefore=` 之前**。准备命令常常正是要往这个目录写东西的那一个；如果目录在它之后才出现，"准备"就名不副实。
- **运行时目录在单元真正停下时删除，且排在 `RunStopPost=` 之后**。清理脚本的常见工作就是删自己目录里的 socket 文件或 pid 文件——先删目录会让最后一条清理命令失败。
- **重启不删**。`Restart=` 引起的重启没有让单元"停下"：状态一直是 active（在 our 四态里停在 STARTING→STARTED 之间的一瞬，但从未 STOPPED）。目录和内容都留给下一代，这正是重启与停止的区别。
- **关机不删**。关机路径在 `after_stop()` 里提前返回（`shutting_down`），后面没有谁还会看这些目录；下一个开机由 `prepare` 重建，幂等。
- **状态目录永不删除**。它的全部意义是"下次还在"。
- **所有目录操作走目录描述符**。创建用 `openat`/`mkdirat`，删除用 `fstatat(AT_SYMLINK_NOFOLLOW)`/`unlinkat`，逐级打开、逐级工作，从不把名字重新拼成绝对路径交给内核去走。名字干净（`hs_relpath_ok()`）是必要条件但不是保证：`/run/foo -> /elsewhere` 时 `RuntimeDirectory=foo/bar` 如果在拼接后的路径上 `mkdir`，`bar` 就落到了根外面。逐级 `O_NOFOLLOW` 打开让这种名字在第一层就失败，清理同样只 `unlink` 链接本身，不进入它指向的目录。
- **不做引用计数**。systemd 允许两个单元共用同一个 `RuntimeDirectory=` 并做引用计数；我们按"一个名字归一个单元"实现：任何一个停止都会删掉它。共用同一目录的两个服务在同一台机器上是配置错误，而不是我们该悄悄妥协的用法。
- **没有 `User=`，所以不 chown**。目录属于管理者（PID 1，root）；等 `User=` 落地时，chown 与 `RuntimeDirectoryMode=` 一起生效，那时这里才需要第二个决策。
- **`.socket` / `.timer` / `Ready=none` 上写了这两个键会得到警告**：它们没有进程，环境变量没有接收者。socket 文件的路径本来就在 `ListenStream=` 里。

两个根可以移动（`--runtime-dir=`、`--state-dir=`），否则每个测试都要写 `/run`，而测试进程通常不是 root。名字在装载期检查（带行号），运行时再查一次：装载器是给人看的，`dirs.c` 是给路径用的。两处判定是同一个函数 `hs_relpath_ok()`——两份拷贝各自漏掉了同一条规则，这就是它们分叉的代价。

- **`.` 和 `..` 一样必须拒绝，而且更危险**。`RuntimeDirectory=.` 解析出来就是运行时根本身（`/run/.`），teardown 从它往下递归，一次 `stop` 就把 `/run` 清空——包括 `/run/helmsman` 里的启动状态和别的服务的 socket。`..` 是爬出根，`.` 是根自己；前者越界，后者等于把"删掉这个单元的目录"执行成"删掉所有目录"。同理拒绝 `:`（`$RUNTIME_DIRECTORY` 的分隔符）与控制字符（会把环境条目切断）。teardown 里还有第三道：目标绝对路径等于根本身时跳过。

### 10.0.8 `CacheDirectory=` / `LogsDirectory=`：同一套骨架，另一个根的语义

四个键共用一条实现路径（`dirs.c` 的 `prepare_one()`：切词、校验名字、建目录、拼 `$KEY`），差别只有根和生命周期：

- **根**：`/run`、`/var/lib`、`/var/cache`、`/var/log`，分别可用 `--runtime-dir=` / `--state-dir=` / `--cache-dir=` / `--log-dir=` 覆盖（测试树、容器）。
- **生命周期**：只有 runtime 在单元最终停止时删除；其余三个与 state 一样永不由管理者删除——缓存可以重建不等于可以替你丢，日志是发生过什么的记录。
- **名字规则与 Mode**：与 §10.0.7 同源（`hs_relpath_ok()`、默认 0755、只对命名的最后一层生效）。

不做的部分：不做引用计数（同一目录被两个单元命名时各建各的，谁也不删——与 state 一致），不做 `chown`（没有 `User=`）。

### 10.0.9 子进程收养：`PR_SET_CHILD_SUBREAPER`

服务会 fork，fork 出来的东西会变成孤儿。作为 PID 1 运行时这不成问题：孤儿归我们，等它们死时 `SIGCHLD` 到我们手里。以 `--allow-non-pid1` 或用户会话模式运行时问题就来了——孤儿归 shell 或真正的 init，我们既收不到 `SIGCHLD`，也不知道那棵子树还在不在。于是同一个管理器在不同模式下看到的世界不一样，`Ready=pid` 这种东西根本没法写。

所以启动时调用 `prctl(PR_SET_CHILD_SUBREAPER, 1)`：内核把所有"该给 init"的后代改交给我们。四条边界：

- **只在非 PID 1 模式调用**。PID 1 本来就是 subreaper，多调一次没有意义。
- **失败必须报错退出**，不静默退化。悄悄变成"看不见 forking 服务"的管理器，比启动失败更坏——用户会以为监督在工作。
- **收养不等于归属**。已登记的服务主进程照旧走 `wait` 与状态机；被收养的进程只在日志里留一条 `adopted process N ended (exit X, signal Y)`，不进任何状态机。它不是任何单元的主进程，没有资格移动四态。
- **日志级别是 NOTICE，不是 WARN**。这不是异常，是正常运行的服务在 fork；每个 helper 一条 WARN 会让所有 daemonizing 的服务看起来都是坏的。但也不能 DEBUG——一个 helper 死于 `SIGSEGV` 正是读日志的人要找的东西，默认可见。

`/proc` 里的父子关系仍然可能比我们的记录更早消失（收养发生在父进程退出的瞬间），所以收养只用于"记录死亡"，身份判定留给 `PIDFile=` 那一步（读文件、校验、记 starttime、事后比对），不靠收养关系反推。

### 10.0.10 `Ready=pid`：`PIDFile=` 是身份，不是 PID

其他每个类型都用"管理器 fork 出来的那个孩子"指认自己的进程。forking 正好相反：管理器 fork 出来的进程**故意退出**，真正的服务活在它的后代里。"它 fork 了"于是不等于"它起来了"，启动进程的退出也不是单元的退出——这是这个类型唯一的新问题，其余全是它的后果。

**启动判据单独定义，不从"父进程退出"推**。四件事依次回答，每一件都有自己的失败措辞：

| 问题 | 答"是" | 答"否" |
| --- | --- | --- |
| 启动进程退出 0 了吗 | 继续看 pid 文件 | `the launcher ended (exit 3, signal 0) without handing over a daemon`，reason 取它自己的状态 |
| `PIDFile=` 是普通文件吗 | 继续看内容 | `is not a regular file`（管道、设备、目录、套接字），`start-failed`；**打开之前就拒绝**，不重试 |
| `PIDFile=` 里有 pid 吗 | 继续校验 | 文件还没出现 → 20ms 后再看，直到启动预算用完（`stopped (timed-out)`）；文件在、内容不是 pid → `start-failed` |
| 那个 pid 还活着吗 | 继续校验 | `names pid N, which is not running`，`start-failed` |
| 它比启动进程更早存在吗 | 采纳，`STARTED` | `which began before this start did`，`start-failed`；**且绝不向它发信号** |

"文件还没出现"和"文件内容不对"必须分开：前者是 daemon 还在写（慢机器、helper 晚一步），等一等就对了；后者等一万年也还是那个内容。把它们合成一个"启动失败"，会让慢机器上正确的服务随机失败；合成一个"继续等"，会让写错路径的单元挂满整个启动预算。

**读一个文件之前，先确认它是文件**。这一条不是洁癖。pid 文件的路径来自单元文件，可能被谁换成了 FIFO；`open(2)` 一个没有写者的 FIFO 会一直等到有人打开写端，而管理器是单线程事件循环，`SIGTERM` 又躺在 `signalfd` 里——那一次 `open` 就是整台机器停在启动上，连关机命令都进不来。所以读法固定为 `open(O_RDONLY|O_NONBLOCK|O_CLOEXEC)` 之后 `fstat`，只认 `S_ISREG`：管道、设备、目录、套接字统一 `ENOTSUP`，一次说清，绝不当"还没写好"去重试。`/dev/zero` 因此也在这一步被拒，64 字节的读上界只是第二道闸。

**身份用 starttime 绑定，不用 PID**。PID 是内核对名字的复用，不是身份。启动进程自己的 starttime（`/proc/<pid>/stat` 第 22 字段）就是上界：daemon 是它 fork 的，不可能比它更早存在。两个数出自同一个字段，是同一只钟的同一种度量，所以**不需要容差**——早哪怕一个 tick，它就是启动之前就已经在跑的进程，也就是仅有的两种坏情况：上一次开机留下的 pid 文件，或内核把号发给了别人。采纳时把 daemon 的 starttime 记进 `main_start_ticks`。

相等是允许的：launcher 自己那一 tick 里 fork 出来的 daemon 仍然是它的孩子。代价是"同一 tick 里的陌生人"与 daemon 在时间上不可分——这在快速机器上不是理论问题：管理器自己就可能和 launcher 同 tick，于是"管理器写了一肚子自己的 pid"会被时间判据接受。所以**管理器按名字排除**：`pid == getpid()` 是独立于时间的一条拒绝，因为放它过去的后果是一次 stop 给自己发信号。

**一个进程只能是一个单元**。身份还有另一半：上界能证明"这个号是这一代启动产出的"，但证明不了"它还没有被别的单元认领"。两个单元写同一个 `PIDFile=` 时，时间这一侧看不出问题——两个启动进程可能只差几毫秒，落在同一个 tick 里，而相等是允许的（那正是"launcher 自己那一 tick 里 fork 的 daemon"的情况）。所以这一问答的不是时间，是所有权：采纳之前看一遍其它单元，谁的 `pid` 与 `main_start_ticks` 与手上这一对完全相同，谁就是它现在的主人——`pid + starttime` 这一对相等就是同一个进程，同一个号换了 starttime 是另一个进程，可以合法地属于别人。答案写清是哪个单元，然后拒绝。放它过去的后果不是状态难看：两个单元握着同一个号，谁的 stop 都会打死另一个的 daemon。

**号码在的地方，号码就是全部身份**。并非每个单元都给自己的主进程记了启动时间：simple、oneshot、notify 的主进程是管理器自己 fork 出来的，没有"启动进程 vs daemon"这一问，所以 `main_start_ticks` 恒为 0。所有权若非要两个数都对，这几种单元就永远认不出来——文件里的号于是一路落到时间判据，而它恰好比本单元的启动进程**晚**出生，时间说"是你的"，一个 forking 单元就采纳了一个 simple 单元的主进程，它自己的 stop 顺手把那个服务打死。这正是这一节要防的那件事从另一扇门进来。所以比较写成：号必须相同；**对方记了时间才比时间**，没记就只比号。

**正在停的主人也是主人**。停止信号已经发出、进程还没死的那一小段时间里，那个号依然有主。把 `STOPPING` 排除在外，一个启动就会采纳一个正在退出的进程——随后它的 stop 还会再信号一次。这条窗口窄到没有测试能稳定地钉住（要两个进程落在同一个 tick 才看得出差别），留着只是因为另一个方向的代价更贵；它不产生新的答案，只是把"同一份错配可能得到哪一句"再收窄一格。

**一份错配，一句话**。上面几条各自成立，但按什么顺序问，决定同一份配置错误会得到哪一句。所以判定收成一个函数（`discover()`），只回答一次：**是这个管理器** → 没这个进程 → 已经是别的单元的主进程 → 比这一代更早 → 这一代自己的 starttime 读不到 → 是这个 daemon。第一个问题排在最前，因为它只是关于一个号码的事实：`/proc` 读不到时它仍然成立，而把它排在读 `/proc` 之后，文件里恰好是管理器的号会被答成"什么也没在跑"——行为仍然是拒绝，错的只是那句话。所有权排在时间之前，因为它是更具体的那一条，也是共用一个 `PIDFile=` 真正会产生的那一条：快机器上时间会放行，只有所有权能拒；慢机器上时间先拒，句子就换了一句。把顺序写死，同一个错误在任何机器上同一句话。

**一个号码只有一个读者**。停止侧原本也照着文件再认一次，好让"停止时刚好出现的 daemon"也能被结束；那条路只有在重试定时器两次读之间那二十毫秒里才走得到，走不到的分支也就没有测试能钉住它——而一个没人能验的判据，和一条错的判据一样危险。所以停一个还在等的 forking 单元时，能结束的只有它派出去的那个启动进程：文件里的号，重试已经在每二十毫秒读一次，何况那个 reader 用的就是这套 `discover()`。极限窗口里晚到的 daemon 无人认领，与"超时之后才出现的号"是同一条边界。

**上界读不到就不认领**。`/proc` 没挂（initramfs 早期）或被隐藏时，拿不到启动进程自己的 starttime，也就没有东西能把 pid 文件里的号绑到这一代上。此时"pid 存在即认领"正是这一节要拒的那件事——旧一代留下的文件会被当成新 daemon。所以答案是 `unbound`、`start-failed`，日志说明缺的是 `/proc`，而不是悄悄把校验关掉。

**同一个零，在停止那侧是另一个答案**。启动侧"没有 starttime"意味着"没有东西可以绑"；停止侧"没有 starttime"意味着"这个单元还持着管理器自己 fork 出来的那个启动进程"——forking 在采纳之前一直是 `STARTING`，`svc->pid` 就是启动进程，一次 stop 要结束的正是它。而"从文件来的号一定带着 tick"（启动侧不会在没有 tick 的情况下采纳），所以"没有 tick"在这里不可能是未被验证的 daemon。两侧都读成 `unbound` 曾经让第二十格立刻红：第二代启动进程还没 fork 就被判成陌生人，stop 于是留它在那跑。

**一个仍然开着的窗口，写在这里而不是藏起来**。`hs_proc_start_ticks()` 对僵尸照样回答——这条不是疏忽，是必须：启动进程退出 0 是 forking 的正常形态，它退而未收的时候正是僵尸，而它的 starttime 是所有比较的上界。曾经把"僵尸不算进程"加进去，八路并发立刻塌成 5/8、3/8，改动已撤，注释改成真话（僵尸照样回答，调用方自己看状态）。留下的代价是：pid 文件指向一个"刚死、还没被 reap"的 daemon 时，身份校验仍会通过，采纳一个尸体。窗口宽度是一次 reap。要堵得在采纳之后立刻再核一次，或者用 `pidfd` 绑定——两件事都不在这一节的范围里。

**停止前再比一次，而且是精确相等**。停止时要发信号的是"这个号"，而号可能已经换了主人：daemon 刚死、内核把号发给一个无关进程。所以 `begin_stop` 与 `RunStop=` 退出之后各查一次 `hs_forking_check_main()`：

- 号码还是那个进程 → 照常发信号
- 两个不同的答案都算"已经没了" → `pid` 置 -1、`STOPPED`、`after_stop`，日志一条 NOTICE 说明是哪种（gone / another process now）

不是"发个信号试试、`ESRCH` 再说"：`kill()` 与"号被复用"之间存在窗口，而窗口里那一枪打死的是别人的进程。这是零容忍的一类错误，所以判据放在发信号之前。

**等待用的是启动预算，不是第二只钟**。等 pid 文件的那段没有自己的定时器：`0` 写在这里就是"不设上限"，和别的形态同一个读法——写这个文件的人要么知道自己的 daemon 多快，要么明确要一直等，两种都是他的权利。到点仍由同一条启动 deadline 说话 `no pid in <file> after N ms`、`timed-out`；forking 自己的重试只负责"再读一次文件"，不负责判断什么时候放弃。

**太晚就等于没有**。启动已经失败之后才写出来的 pid 文件不会被采纳：那个 daemon 对这一代启动来说是陌生人，单元状态保持 `failed`，之后的 stop 也不会因为文件里有号就发信号。容器里没有 cgroup 可收尾，所以它活着是"没人认领"，不是"被漏杀"——该收的只有已采纳的那一代。

**过程中的几个约定**：

- 启动进程还在跑时收到 stop：pid 文件若已经写了 daemon 且校验通过，就采纳它再走正常停止；没有就不发任何信号，直接结束——一个陌生号不能因为一次 stop 就挨一枪
- daemon 自己死了（先采纳、后退出）：它就是 `svc->pid`，走正常 reap、正常状态机、正常 `Restart=`；收养那条 NOTICE 只留给"不是任何单元主进程"的后代，否则每个 forking 单元都像在制造垃圾
- `WatchdogSec=` 与 `Accept=yes`：前者照常（daemon 继承启动进程的 `$NOTIFY_SOCKET`，`SO_PEERCRED` 比的是采纳后的 pid）；后者在加载期就是 ERROR——实例是连接本身，不是一个藏在后面的 daemon
- 没有 `PIDFile=` 的 `Ready=pid` 是加载期 ERROR，相对路径也是；`PIDFile=` 配别的类型只给 WARN（键认得、但没人读它）

**不做的**：不做 systemd 的 `GuessMainPID=`（猜出来的 pid 正是这一节要拒绝的东西）；不检测"是不是真的 daemonize 了"（`setsid`、双 fork 都无所谓，pid 文件说谁就是谁）；不因为采纳失败就去杀进程树里"看起来像"的那个——`KillMode=` 只管已采纳的那一代。

**活的证据分两个文件，按"问题是谁的"切**。700 行是硬门禁，而这两组格子本来就在问两件事：谁是这个单元，以及管理器拿这个答案去做什么。

`tests/integration/forking.sh` 二十一格问第一个问题：

1. 干净交接（pid 文件指名活着的孩子，stop 打得中它）
2. 启动进程自己失败，理由是它的状态
3. 启动进程正常退出、文件始终没出现：等到预算为止
4. 文件里的号已经死了
5. 文件里的号早于这一代启动（过期文件，或号被内核重新发出）——拒绝，且那个进程不被信号
6. 启动进程还在跑时收到 stop
7. daemon 自己结束，单元说自己结束了，不被当成收养来的垃圾
8. 空文件被等出来，最后写进去的 daemon 就是单元
9. 启动进程死于信号，按信号报
10. 等待中的 stop 由 stop 结束，不是由预算
11. 文件里是垃圾
12. 收不回来的 daemon（被采纳后背后被打死）：死亡不经过 SIGCHLD，stop 是发现它的地方
13. 隔两代 fork，文件是唯一证据
14. `PIDFile=` 是目录：一个 open 的时间就结束，不是等一个预算
15. `/dev/zero`：64 字节上界是第二道闸，fstat 是第一道
16. 第二代（第一代的号随它一起被忘掉）
17. 采纳之后 `RunAfter=` 失败：刚接过来的 daemon 随这次启动一起结束
18. 太晚写出来的文件不改变失败状态，也不被采纳
19. 文件写的是管理器自己的号：拒绝，且管理器活过这次拒绝
20. 第二代启动进程不被第一代 daemon 的 starttime 判成陌生人
21. FIFO：状态 `failed`、消息点名"不是普通文件"、管理器仍在回答——这一格的失败形态不是状态不对，是管理器在 `open` 上消失了

`tests/integration/forking-policy.sh` 九格问第二个问题，每个单元 `AtBoot=false`（这些格子自己驱动启动，启动期多出来的一代会让"交接了几次"这个断言失真）：

1. `Restart=on-failure` + daemon 退出 0：停了就不再起来（被采纳进程自己的状态是决策的输入）
2. 同样形状退出 7：第二代，号不同——复用了旧号的"重启"是在采纳一具尸体
3. `/dev/null`：一次 open 的时间里被拒，不是等一个预算
4. `Restart=always` + stop：策略不跟请求讲价，而且 stop 停的是"此刻这一代"——只清状态不停进程，等于留一个 daemon 挂在"stopped"这个名字下
5. 两个单元指同一个 pid 文件：第二个的启动进程什么都没写，它看到的是别人的 daemon——拒绝，且不去信号别人的 daemon。这一格**不钉措辞**：慢机器上是"比你这一代更早"，快机器上两个进程落在同一个 tick，能拒的只有所有权，同一句错配在两种机器上两句话是时间判据的本性；钉措辞的那一格是第 7 格
6. reload 在飞：第三种孩子，身份穿过它不变，之后的 stop 仍打得中
7. 时间说"是"、只有所有权说"不是"：b 的启动进程先活着，a 的 daemon 后出生，于是 a 的号比 b 这一代更**新**——时间判据会放它过去，唯一能拒的是"它已经是 a 的主进程"。这一格把时钟放在错误的一侧，所以它钉的是所有权的措辞（"already the main process of late-a.service" + "one process cannot be two units"），换一台机器也不会变。同一格里还问所有权不粘手：a 停掉之后，a 的号归无人，第三个单元用同一个文件起自己的 daemon 必须成功——一个活得比单元久的检查会让这个文件对所有人失效
8. 别的一半所有权：文件里是**simple 单元**的主进程。这种单元不给主进程记启动时间，号又是比 forking 这一代的启动进程更晚出生的——时间判据会说"是你的"，只有"号相同即认领、时间有才比"的写法能拒。断言三件事：状态 `failed`、所有权那句话、以及 plain 仍是 `started` 且进程活着（放过去的后果不是状态难看，是它的 stop 打死另一个服务）
9. 正在停的主人仍是主人：`stubborn.service` 无视 `SIGTERM`（`trap "" TERM`），于是 stop 发出后它在 `stopping` 里停满 `TimeoutStopSec=`，主进程照旧活着。此时 `stoper.service` 拿同一份 `PIDFile=` 启动：时间判据会说"比这一代早"，从而用错的理由拒绝；只有把 `STOPPING` 也算主人的写法才会答"它已经是 stubborn.service 的主进程"。这一格钉的正是那句话——摘掉 `STOPPING`，拒绝照样发生，句子换了，格就红。窗口从脚本这一侧关闭（断言读完直接 `SIGKILL`），所以 15 秒的预算只是给负载留的余量，不是这一格的耗时。

`tests/unit/test-forking.c` 管纸面那一半：缺 `PIDFile=`、相对路径、`Accept=yes`、错配的 WARN，pid 文件的十种形状（无换行、CRLF、前导零、`pid_max` 两端、粘了字母、两个数字、超长、目录、`/dev/zero`、FIFO），`bind` 的六个边界（相等、差一个 tick、未记录、启动进程 tick 为 1 而 pid 为 0、已被 reap、僵尸仍回答），以及三件只有纸面能钉住的事：符号链接按目标判（检查的是 open 落到的那个东西，所以"稳定名字 + 改指向"能用，而指向 `/dev/zero` 的链接照样被拒）、unix socket 立刻被拒且不落在"再等等"的集合里（否则启动会为一个永远不会来的答案等满预算）、以及僵死的进程仍然回答 starttime（启动进程退出 0 是 forking 的正常形态，它退而未收的时候正是僵尸，而它的 starttime 是所有比较的上界——曾经加过"僵尸不算进程"，八路并发立刻塌成 5/8，这条单测就是那次回退留下的钉子）。

`tools/mutate-forking.py` 是这一套的照妖镜：十九条语义变异，先由单测判、单测没抓住才去起一个真的管理器跑两个集成脚本，要求十九条全部被抓。两个判官的分工写在脚本头上：纸面的错在纸面上抓，活得错才值得一次进程启动。

其中七条是这一轮补的：`stop-side-zero-is-unbound`（stop 侧把"没有记录的启动时间"读成"未绑定"，第二十格立刻红——forking 在采纳前持的是这个管理器自己 fork 的启动进程，stop 就是要结束它；而"从文件来的号一定带着 tick"，所以"没有 tick"在这里不可能是未被验证的 daemon）、`a-clean-exit-is-a-failure`（把"正常退出"算成失败，`Restart=on-failure` 就会重启一个自己停干净的服务）、`one-process-two-units`（把所有权那一问的状态判据翻成"没有单元能回答"，第七格立刻红——它在 CI 上本来是红的，两个启动进程只差 4ms，落在同一个 tick 里而被"相等允许"放过）、`self-guard-dropped`（摘掉 `pid == getpid()` 那条按名字的排除，第十九格红——同一 tick 上时间判不出"这是管理器自己"）、`owner-with-no-clock`（所有权只比号不比时间那半改回"两个数都要对"，第八格红——simple 单元的主进程永远认不出来，文件里的号被当成自己的 daemon 采纳）、`stopping-owner-is-not-an-owner`（把 `STOPPING` 从所有权的状态集合里摘掉，第九格红——它证明那一格钉的是措辞而不只是"某个拒绝"，因为摘掉之后拒绝仍然发生，只是理由退回了时间）、`unbound-adopts-anyway` 与 `not-a-regular-file-anyway`（上一轮随 FIFO/fail-open 一起补的两条，由单测判）。第三条原本写的是 `a-request-is-not-final`——把 `after_stop` 里那个 `stop_requested` 判断摘掉——它**活了下来**，因为同一个事实在决策函数里已经挡了一次（`TERMREQUEST` 不算失败），两层判断互为备份，摘掉一层没有测试看得出。摘掉的那条留在本节，作为"重复判断是故意的"的记录：换个位置的变异才问得出真问题。

### 10.1 实现要点（M1 落地）

- `Ready=` 目前实现 `spawn` / `exec` / `exit` / `none` / `notify` / `pid`（`dbus` 预留，见 §9.2）
- 就绪判定三种语义必须分清：管道关闭但无字节、管道有字节、环境变量持 fd 号——三条路径的失败处理各不相同
- `SIGCHLD` 走 signalfd，**先派发信号再派发 fd 事件**；readiness EOF 分支在报失败前主动 `waitid(WNOHANG)` 收尸，否则事件里带不出退出状态
- 重启限流是两个独立旋钮：重启间隔、以及"窗口内重启次数超限"
- 默认值必须让文档行为成立：`Restart=on-failure` 必须把"非零退出"与"被信号杀死"都算失败，否则它静默失效
- 停止：`SIGTERM` → 等 `TimeoutStopSec=` → `SIGKILL`；用户级 `cgroup.kill` 优先，一次杀干净
- 子进程 fd 卫生：除 0/1/2 与显式传入的 fd 外全部关闭或 `CLOEXEC`

已落地（M1）与由实现反推的结论：

- **子进程必须复位信号掩码**。PID 1 为 signalfd 屏蔽了 `SIGTERM/SIGINT/SIGHUP`，
  而 fork 继承掩码、`execve` 也不复位它。不显式 `sigprocmask(SIG_SETMASK, 空)`，
  每个服务都会带着"TERM 被屏蔽"启动，只能靠 SIGKILL 结束——第一次联调就是
  这样抓到 2 秒超时后才被杀的。
- **exec 失败用错误管道判定**，不是 `fork` 成功就等于启动成功：管道 close-on-exec，
  EOF 表示真的 exec 了，4 字节 errno 表示没有，服务因此永远不会带着谎言进入
  `started`。
- `oneshot` 停在 `starting` 直到自己退出；`simple` 在 fork 之后立即 `started`
  （没有就绪协议，也不假装有）。
- 显式停止会**清零重启计数**，否则"手动停下再启动"的服务会因为旧计数立刻放弃。
- `Run` 在**加载期**切成 argv（`hs_cmdline_split`），引号规则见 §5.2。
  好处有两个：引号写错在 `helmsman-check` 就报，不用等第一次启动；子进程拿到的是
  现成的 argv，fork 之后不再做任何解析。
- fork 与 exec 之间的代码无法被 gcov 统计（exec 会丢掉子进程的计数器），
  该区段在覆盖率报告里显式排除；切分逻辑本身在 `test-cmdline` 里单独覆盖。

### 10.2 就绪的三条路（`Ready=notify`）

三种"起来了"的含义，写在一起才看得出它们的差别：

| `Ready=` | 什么时候算 `started` | 谁说了算 |
|---|---|---|
| `spawn` | fork 成功 | 管理器 |
| `exec` | `execve()` 返回 | 内核 |
| `exit` | 进程自己退出（`starting` 里等） | 进程的退出 |
| `notify` | 进程在 `$NOTIFY_SOCKET` 上写 `READY=1` | 进程自己说的话 |
| `pid` | `PIDFile=` 里的号回答了 | 守护进程写下的号 |
| `none` | 没有进程：进入 `started` 就是全部 | 管理器 |

`notify` 是唯一一条"进程说了算"的路，也是唯一一条能把"进程活着"和"进程能干活"分开的路：fork 回来只证明二进制能 exec，不证明它连上了数据库、读完了配置。

机制上：

- **通道**先于 fork 建立。路径是 `/run/helmsman/notify/<unit>`（`sun_path` 108 字节，`HS_NOTIFY_PATH_MAX` 96 用满它），`AF_UNIX` 数据报，`SOCK_CLOEXEC`，`chmod 0600`。服务在 `starting` 里没有这条通道是不可能的——那等于永远等一个不会来的消息，所以建不出来就不启动（`exec-failed`）。
- **环境变量是管理器的，不是单元的**：`NOTIFY_SOCKET=` 在单元的 `Environment=` 之后写入，单元文件覆盖不了它。这与 systemd 的次序一致，也让"服务自己伪造一条就绪通道"这件事没有入口。
- **凭证要查，不靠信任**：`SO_PASSCRED` 让内核把发送者的 pid 塞进控制消息；`READY=1` 必须来自服务自己的 pid，否则打一行警告并丢弃。这不是完整的 systemd（它比 cgroup 归属），但挡住的是真实会出错的那一种：陈旧进程、地址写错、shell 脚本手滑。
- **`READY=1` 只在 `starting` 里有意义**：已经 `started` 还说 `READY=1` 记一行警告，不改状态；`STATUS=` 只进日志，不参与判断；`RELOADING=` / `STOPPING=` / `MAINPID=` / `WATCHDOG=` 属于协议的下一层，见到就忽略——客户端比我们多说几句，仍然是正确的客户端。
- **超时复用启动预算**：`notify` 服务和 `oneshot` 一样停在 `starting`，所以 `TimeoutStartSec=`（默认 90 秒）对它是同一条机制，不是第二套定时器。到点先记账 `timed-out` 再 `SIGKILL`，reap 时跳过状态事件。
- **socket 属于这一代进程**：进程被 reap 就关 fd、删路径；下一次启动重新 bind。路径上残留的旧 socket 先 `unlink`——不然第一次崩溃会让第二次永远起不来。

### 10.3 第二种单元：`.socket`（按需激活）

到目前为止仓库里只有一种单元：`.service`。`.socket` 是第二种，因此先有一层"单元有 kind"：

- **后缀决定 kind，文件里没有键能改它**。`hs_unit_kind_of_name()` 看 `.socket`，其余都是 service；`hs_unit_scan()` 扫两种后缀，`hs_unit_name_normalize()` 认识 `.socket`（否则它会把 `foo.socket` 当成 `foo.socket.service` 去找，然后静默丢掉——这个坑踩过一次）。
- **kind 在加载前定好**：`hs_unit_load_kind()` 先写 `cfg->kind` 再解析，因为"`Run=` 是必需的"这条规则本身就依赖 kind。加载后 `hs_unit_check_kind()` 双向检查：socket 单元带 `Run=` 是错误（它没有进程），非 socket 单元出现过 `[Socket]` 里的键也是错误（地址属于 socket 单元）——判据是 `socket_seen`（解析时"某个 `[Socket]` 键 apply 成功"打的标记），不是"有没有 `ListenStream=`"，这样 `SocketUser=` 单独出现也逃不掉。

配置在 `[Socket]`，九个键：

| 键 | 含义 |
|---|---|
| `ListenStream=` | 流式监听，可重复（最多 8 个地址） |
| `ListenDatagram=` | 数据报监听，可重复 |
| `SocketMode=` | socket 文件的权限，八进制（`0660`），上限 `07777`；默认 `0600`。`true`/`false` 仍被接受，分别等于 `0666`/`0600`——这是本键还是布尔值时写下的文件 |
| `SocketUser=` | socket 文件的属主，名字或数字 uid；默认是管理器的 |
| `SocketGroup=` | 属组，名字或数字 gid |
| `Service=` | 连接到来时启动的服务；默认同名。裸名补 `.service` |
| `ReusePort=` | `SO_REUSEPORT`：多个进程绑同一端口，内核在它们之间分流 |
| `FreeBind=` | `IP_FREEBIND`/`IPV6_FREEBIND`：绑一个还没配上来的地址 |
| `PassCredentials=` | `SO_PASSCRED`：服务可以读到连接者的 uid/gid/pid（`SCM_CREDENTIALS`） |

`SocketMode=` 必须是八进制是这一层的分界线：systemd 里它确实是八进制，而 helmsman 早先把它当成布尔。既然 INI 只保留 systemd 那一套拼写（见 3.x），就必须是八进制；布尔拼写只作为兼容保留，写 `SocketMode=0644` 的文件在任何一边意思都一样。

属主在 `bind` 之后、`chmod` 之前设置：`chown` 会清掉 set-id 位，反过来做会静默丢掉它们。解析不出用户或组（`getpwnam`/`getgrnam` 返回空）就是 bind 失败，并且把刚创建的 socket 文件删掉——一个权限属于别人的监听器不是"差不多能用"。纯数字按 id 解释，不查名字表：`/etc/passwd` 里不一定有那个名字，而 uid 是内核唯一认的东西。

属主与模式只能按路径改，不能走 fd——这一条是实测出来的：AF_UNIX 的描述符挂的是 sockfs 的 inode，对它 `fchmod`/`fchown` 之后 `fstat` 报 0600、`stat(path)` 仍是创建时的 0755。客户端打开的是路径，所以改动必须落在路径那一侧。

三个 sockopt 只在适用的地址族上生效：`ReusePort=`/`FreeBind=` 对 Unix 套接字是静默忽略（没有端口可复用、没有地址可"未配置"），不报错也不警告——写在一个同时含 TCP 与 Unix 地址的单元里是正常写法。

地址写法三种，都在 `hs_socket_bind()` 里解析：`host:port`（IPv4、`[v6]:port`、`:port`、`*:port`；端口只认十进制）、`/path`（Unix 套接字，`bind` 前先 `unlink` 残留）、`@name`（抽象命名空间，首字节 NUL，没有文件也没有权限）。

机制：

- **bind 发生在 socket 单元被激活时，不是有连接时**。`start` 一个 socket 单元＝把地址占住，状态直接 `started`（它没有进程，`pid` 保持 -1）。任何一个地址绑不上就是 `start-failed` 并关掉已经绑好的那几个——半个监听器等于一半连接被挂住。
- **连接到达才启动服务**：默认同名，`sshd.socket` → `sshd.service`；写了 `Service=` 就按它来，于是 socket 可以叫任何名字、一个服务也可以被多个地址拉起。反查（"这个地址归哪个服务"、"这个服务该继承哪个 socket"）因此不能靠后缀，改成遍历所有 socket 单元比较目标名。目标服务不存在只记一行警告，监听保持。`Service=` 指向 `.socket`/`.timer` 是加载期错误：那不是能启动的程序。
- **fd 通过 `$LISTEN_FDS` 传，不从 3 以外的地方传**：fd 落到 3..3+n-1，`close-on-exec` 清掉，`LISTEN_FDS`/`LISTEN_PID` 在 `child_env()` **之后**写入（单元 `Environment=` 覆盖不了），`LISTEN_PID` 用子进程自己的 `getpid()`。手动 `start sshd.service` 也走同一条路：`hs_socket_inherit()` 找不到活动的 socket 单元时会先把它激活。
- **触发后解除武装，服务停止后重新武装**：监听 fd 是水平触发的，连接没人 accept 就一直可读。第一次触发时 `hs_loop_set_fd_events(src, 0)`，同名服务进入 `stopped`（`after_stop()`）时恢复 `HS_EV_IN`。少了后半句，socket 单元就是一次性的；少了前半句，管理器会按循环轮次反复"启动一个已经启动的服务"。
- **手动启动的服务照样拿到 fd**：`start sshd.service` 会先激活服务对应的 socket（按 `Service=` 反查），把它的 fd 从 3 开始交出去；socket 绑不上是警告，不是让服务静默地"没有 socket"。
- **stop socket 不杀服务**：停止只关 fd、删 socket 文件，服务有它自己的停止边。这与 systemd 的默认依赖（socket 停止拖服务）不同，是有意的选择：一个地址与一个进程的生命周期不必然同步，而静默杀进程比多做一步更难查。
- **不做 `Accept=yes`**：每连接 fork 一个实例是另一套执行模型（实例命名、并发上限、`StandardInput=socket`），不是开关。


### 10.4 第三种单元：`.timer`（定时触发）

`.timer` 与前两种是同一个模型：后缀决定 kind（`HS_UNIT_TIMER`），单元自己没有进程，到了点去启动同名 `.service`。`backup.timer` → `backup.service`，后缀是全部耦合。

`OnCalendar=` 的语法完整实现 systemd.time 的日历表达式，不是"每天/每周"的简写：

```
[Weekdays] [Date] [Time] [Timezone]
Thu,Fri 2012-*-1,5 11:12:13
```

- 每个字段都能写 `*`、逗号列表、`a..b` 范围、`v/step` 重复、`a..b/step`；星期可环绕（`Sat..Sun`）。
- 日可以用 `~` 从月末数：`*-02~03` 是二月倒数第三天，`Mon *-05~07/1` 是五月最后一个周一。
- 秒支持到微秒，四舍五入（systemd 的 `05:40:23.4200004/3.1700005` → `23.420000/3.170001`）。
- 省略日期补 `*-*-*`，省略时间补 `00:00:00`，两位年份补成 20xx（`12-*-*` → 2012）。
- 别名 `minutely`/`hourly`/`daily`/`weekly`/`monthly`/`quarterly`/`semiannually`/`yearly` 全部展开成同一个结构。
- 时区支持 `UTC`/`Z`/`GMT`/`±HH[:MM]`/IANA 名。

`hs_calendar_format()` 按写入时的形状打印：范围还是范围（`12..14`），列表排序去重（`3,1,2` → `01,02,03`），重复保留步长（`1/2` 仍是 `01/2`），星期合并成三段以上的区间（`Mon..Thu,Sat,Sun`）。这让 `format` 可以直接用于 `cat`/`status` 的回显，也反过来当解析器的对照测试。

`hs_calendar_next()` 给出严格晚于某时刻的第一个匹配。它按本地时间逐日推进（用 `mktime` 过月长、闰年和 DST），最多看 8 年；8 年内无解返回 0，`hs_calendar_valid()` 也以"能否在未来 8 年内命中"为判据，所以在加载期就能拒绝 `*-02-30` 这种永远不成立的表达式。

DST 的处理分两个方向，都是"墙钟说什么就做什么"：春季跳过的小时里的时刻不存在（`mktime` 归一化出的本地时间与请求不符，直接拒绝），不会为了它提前或推后；秋季回拨的小时里同一个本地时刻出现两次，两次都是真实的墙钟时刻，因此各触发一次——`mktime` 分别按夏令时和标准时读一次就能找到两个瞬刻，服务过的那个被水位挡掉，另一个照常触发。

时区处理有一个坑值得记下来：glibc 的时区缓存以 `getenv("TZ")` 返回的**指针**为键，`setenv()` 往往复用同一块缓冲区，于是值变了、缓存没变。解法是先 `unsetenv("TZ")` 再 `setenv()`，强制下一次 `tzset()` 重新解析。`UTC` 另外用固定偏移 `XXX+0` 表示而不读 zoneinfo 文件——有些镜像里的 `/usr/share/zoneinfo/UTC` 被替换成了别的内容，而固定偏移不会被替换。

配置在 `[Timer]`：

| 键 | 参考点 | 是否重复 |
|---|---|---|
| `OnBootSec=` | 管理器启动 | 否，只跳一次 |
| `OnActiveSec=` | 本 timer 单元被激活 | 否，只跳一次 |
| `OnUnitActiveSec=` | 同名服务上次启动 | 是 |
| `OnUnitInactiveSec=` | 同名服务上次停止 | 是 |
| `OnCalendar=` | 墙上时钟 | 是 |
| `Persistent=` | 不是触发器，是 `OnCalendar=` 的修饰：停机期间错过的要补 | — |
| `AccuracySec=` | 不是触发器，是唤醒粒度：截止时刻向上取整到它的倍数 | — |
| `RandomizedDelaySec=` | 不是触发器，是抖动：在取整之后再随机推迟这么久 | — |
| `Unit=` | 不是触发器，是目标：默认同名 `.service` | — |

时间跨度复用 `[Service]` 那套解析（`200ms`/`1s`/`1min 30s`），并且和 systemd 一样接受不带单位的纯数字（按秒）。`UINT64_MAX` 表示"这个键没写"，因为 0 是合法偏移。

机制：

- **一个 timer 单元只持有一个 loop 定时器**。任何可能改变下一次触发的事件——timer 单元启动/停止、服务启动/停止——都从头重算截止时刻，而不是修补旧值。代价是每次事件几个算术，收益是不存在"陈旧截止时刻在一个空闲单元上点火"这类 bug。
- **`OnUnitInactiveSec=` 的参考点是"一代进程被 reap 的时刻"，并且只写在一处**（`on_reap()`，`svc->pid = -1` 的那一行之后）。它不能写在状态变成 `STOPPED` 之后：一次失败的启动从来没有过进程，却也会走到"停止"的收尾里；一个已经停着的单元再被 `stop` 一次也还是 `STOPPED`。两种情况都会把参考点推到"刚刚"，于是 `OnUnitInactiveSec=5min` 每被无关操作碰一下就再等五分钟。写在 reap 处，天然是每代一次。
- **`OnUnitInactiveSec=` 只在目标当前确实 inactive 时才安排**：`Starting`/`Started`/`Stopping` 三种状态都不算 inactive，一个跑了半小时的服务半小时内没 inactive 过，用它半小时前的 `stopped_ms`（或 `boot_ms`）加间隔只会算出一个落在过去的时间戳，于是一个"服务本来就没停"的 timer 每五秒点火一次。活动期间不安排任何截止时刻，等 `hs_timer_notify()` 在真正的停止里把它重新武装。
- **从没停过的服务按"开机时就已是 inactive"起算**：`stopped_ms == 0` 时用管理器的 `boot_ms` 作基准。只写 `OnUnitInactiveSec=5min` 的 timer 因此在开机五分钟后响一次，之后跟着服务的每次停止滚动——否则它会在"服务从未跑过"的状态里永远等一个不会来的第一跑。systemd 在这里用 epoch 0 作基准（等于立刻到期），取 `boot_ms` 是同一个意图、但没有"开机瞬间触发"的惊跳。基准加间隔落在过去时不补跑，与 `OnBootSec=` 一致：补跑的代价是一个目标起不来的服务被每轮循环重新点火（`stopped_ms` 不会因为启动失败而前移），而"错过就错过"最多让一个本就没停过的服务等到它下一次真停。
- **`stop` 一个没有进程的单元也走完整收尾**：`PID <= 0`（internal，或早早失败的启动）过去在这里直接 `report_state` 就返回，跳过了依赖通知、socket 重新武装、timer 重算。于是"停下来"这件事对等在它上面的单元从未发生。现在这条路径与 reap 之后共用 `hs_service_after_stop()`。
- **`OnCalendar=` 跟随墙上时钟，不换算成一次性单调截止时刻**。日历点是对墙上时钟的承诺，拨表就必须能改变它；折成单调截止时刻的那一刻，时钟再也影响不到它。于是每 ≤1 秒重问一次日历（监督 tick，`HS_CAL_TICK_MS`），并带一个标记 `cal_last_usec`：搜索永远从它严格之后开始。
- **回拨那一天要扫完再取最早**：秋令时结束时本地时钟倒退，同一个本地时刻出现两次读数，而且更晚的本地分钟可能落在更早的即时上。搜索因此从标记所在本地日的 `00:00` 起步，把这一天里所有候选按即时比出最小者再返回，而不是撞到第一个就交卷——否则"每分钟/每小时"的表达式会在回拨段里停一段，日表达式也会漏掉第二个读数。边界取本地日本身，不假设回拨幅度：`tzdb` 里出现过超过一小时的段，用"回退 N 小时"做起点会把算法正确性押在一个猜出来的常数上。代价是一天最多 1440 次候选计算，且只在这一天命中时才做。
- **拨回去不会重发**：标记落在未来，定时器在墙上时钟走回来之前不触发——那些点已经服务过。早先"每次 arm 从 now 起算"的写法会让时钟拨回后把同一分钟再跑一次。
- **拨向前跳过的点合并成一次**：不管跳过一分钟还是五年，都只补跑一次，标记直接推到"现在所在那一秒的末尾"（`second_end()`），下一次搜索从下一秒往后。按点逐个推进会在跳几年时把上限跑满还追不上现在，于是每个 tick 都补跑一次。
- **`AccuracySec=` 与 `RandomizedDelaySec=` 仍作用在日历点上**：取整只挪点，抖动按点抽取一次并记住（`cal_jitter_us`）。监督 tick 每秒重抽一个抖动，等于让截止时刻每秒往后走一点，永远不会到。
- **时区变化**：点在每次重问时按当前 `TZ` 重新走 `localtime()`，所以换时区后下一次就是新时区里的下一个整分/时刻。
- **`Persistent=` 的起点**：激活时从 stamp 取标记（没有记录视为从未跑过，同样补一次）；不 Persistent 则从"现在"开始，只认未来的点。
- **一次性与重复的区分**：`OnBootSec=`/`OnActiveSec=` 在触发后标记为已用；`OnCalendar=` 与两个 `OnUnit*Sec=` 每次都重算，所以它们会周期触发。一个只响一次就沉默的定时器看起来"测试通过"，在生产里是无用的。
- **每个一次性触发器各自消费，一次触发不会同时作废另一个**：判定用的是"**该触发器自己的原始截止时刻是否已过**"，不是"这次唤醒是谁负责的"——唤醒可以被 `AccuracySec=` 合并，被消费的是真的到期了的那几个。早先两个标志在同一次触发里一起置位，`OnBootSec=10s` 加 `OnActiveSec=30s` 会只剩 10 秒那一跳。原始截止时刻用未取整、未加抖动的那一个：窗口只推迟唤醒，不改变问了什么。
- **已经过期的截止时刻按"现在"算，不往后推一个周期**：`consider()` 拿到早于当前水位的候选时把它钳到 `now`（`if (cand < now) cand = now;`）。早先的写法是"候选已过 → 取下一个周期"，对一次性触发器等于把这一跳静默吃掉：`OnBootSec=` 在关机很久之后启动时只剩最后一跳，而 `OnActiveSec=0` / `OnUnitInactiveSec=0` 这类"立刻"根本没响。它们本来就是一次性语义，正确答案是"现在"，不是"下辈子"。`tests/integration/timer-overdue.sh` 把三种都钉了一遍，各自断言 started 且只触发一次。
- **没有可启动的服务也继续计时**：找不到目标服务只在每次触发时记一条警告，之后照样按重复触发器重算。早先这里 `return`，于是一个 `OnCalendar=` 的 timer 在目标服务缺失后第一次触发就永久沉默——这个 bug 一次触发就自我固化了。
- **stop timer 只拆定时器**，不碰服务：与 socket 同一个理由，触发器和被触发者各有自己的生命周期。
- **`Persistent=` 的判断从"上次触发"往后看，不是从"现在"往前看**。启动定时器时读 `/var/lib/helmsman/timers/stamp-<unit>` 里记录的时刻作为上次触发时刻；若 `hs_calendar_next(上次触发)` 已经早于现在，说明中间至少错过一次，立刻补跑一次。反过来用"现在"判断会得到恒真的结论——`next(now)` 永远在未来——那样每次开机都会多跑一次。没有 stamp 文件视为从未跑过，也补一次（systemd 同此）。补跑触发后立刻把 stamp 写成现在，所以同一天内重启 timer 单元不会再补。
- **stamp 记录"消费掉的触发"而不是"成功的执行"**：写在启动服务之前。服务启动失败时这一跳仍然算用掉了，否则一个坏单元会变成每次开机重试的循环。
- **记录的是水位本身，不是文件的 mtime**。文件内容是十进制微秒（`second_end(now)`），与运行时水位 `cal_last_usec` 是同域同值，只在一次 fire 时写。用 mtime 会让记录落进第二个时钟（文件系统时间），时钟被挪动后"按哪个钟去重"就说不清；内容则始终是定时器自己算出的那个数。写入走临时文件 + `fsync` + `rename`，崩溃只会留下旧记录或新记录；`fsync`/`rename` 失败记一条 WARN，水位仍向前推进——丢的是一次去重，回退才是不能接受的。
- **模拟时钟下的水位也是模拟时间**。`--test-clock=` 替换的是 `CLOCK_REALTIME` 读取，stamp 写的内容因此也是模拟时刻；同一模拟时间上重启，读到的是同一个水位，重复触发不会发生。
- **stamp 目录可以用 `HELMSMAN_STATE_DIR` 覆盖**，默认 `/var/lib/helmsman`。目录建不出来只是丢掉下一次的补跑，不阻止定时器工作，所以 `mkdir -p` 是尽力而为。
- **`Persistent=` 只对 `OnCalendar=` 有意义**：`OnBootSec=` 这类单调偏移没有"机器关着时"可言。写了 `Persistent=yes` 而没有 `OnCalendar=` 不报错，只是什么也不做。
- **`AccuracySec=` 把截止时刻向上取整到自己的倍数**（`(due + acc - 1) / acc * acc`），于是为同一个窗口武装的定时器在同一毫秒到期；`epoll_wait` 的超时取最近的那个，一次返回把所有到期的 timerfd 一起交出来——这就是合并唤醒，不是"看起来像合并"。向上取整只会让定时器晚到、不会早到，取整结果等于现在就在现在触发。默认 **0（精确）**，这一点与 systemd 不同（它默认 1min）：`OnActiveSec=1` 被悄悄改成六十秒，是没人要求过的惊吓。
- **`RandomizedDelaySec=` 在取整之后再叠加**：数目在 `[0, d]`，来源优先 `getrandom(2)`（**`GRND_NONBLOCK`**：PID 1 在早期启动等熵池初始化会把整个管理器阻塞住，抖动可预测一点不值得这个代价），取不到就用单调时钟与 pid 凑一个——抖动只需要"每次开机都不一样"，不需要不可预测。它解决的是几千台机器同一个单元同时醒来，而不是单机。
- **截止时刻的所有加法都饱和**：`acc` 与 `due` 都是 `uint64_t`，`(due + acc - 1)` 是唯一可能溢出的写法，改成 `due + (acc - due % acc)`，并在 `sat_add()` 里封顶到 `UINT64_MAX`（`consider()` 早已把 `UINT64_MAX` 当作"没有下一次"）。溢出的截止时刻等于一个落在过去的时间戳，也就是一个立刻触发、然后永远立刻触发的定时器。配置一侧也有限制：时间跨度解析上限 365 天，远在类型上限之内。
- **`Unit=` 打断名字映射**，也顺带打断了反向查找：服务启停后需要通知"哪个 timer 在看我"，早先按 `foo.service` → `foo.timer` 直接算名字，现在遍历所有 timer 比较各自的目标名（`starts()`）。`Unit=` 只能指向 service：指向 `.timer`/`.socket` 在加载期报错，一个触发器启动另一个触发器不是组合，是循环。写空的 `Unit=` 由加载层当作"没写"。名字还必须是能解析的单元名——含 `/`、空白或超过 `HS_UNIT_NAME_MAX` 一律在加载期拒绝，否则错误要等到第一次触发才出现（与 `Service=` 同一条规则）。


---

### 10.5 第四种单元：`.mount`（含 swap）

已经落地的三层：**原语**（`src/mount/mp.c` 的 `hs_mount_point` / `hs_mount_point_fallback` / `hs_mount_info` / `hs_mount_where_ok`，`src/mount/opt.c` 的 `hs_mount_flags`）、**加载层**（`[Mount]` 的九个键进了 `src/unit/field.c`；`.mount`/`.swap` 两个后缀都判成 `HS_UNIT_MOUNT`；`src/unit/mount-kind.c` 做"What= 与 Where= 是否成立、名字是否是这条路径、别的 kind 的键有没有混进来"；`src/unit/escape.c` 的 `hs_unit_name_escape()` 是命名转义的唯一实现，cgroup 的 leaf name 已改用它）。

与**运行期**（`src/mount/unit.c` 的 `hs_mount_unit_start/stop`，接在 `src/service/mount-unit.c`：建挂载点、adopt 比 `what`/`fstype`、`DirectoryMode=`、`LazyUnmount=`/`ForceUnmount=`/`SloppyOptions=`/`DeviceWait=`、`Type=swap` 走 `swapon(2)`/`swapoff(2)`、挂完回问 statx 加 mountinfo）。

**reload 就是 remount**：`hs_mount_unit_reload()` 用 `mount(NULL, where, NULL, MS_REMOUNT | flags, data)`——`What=`/`Type=` 传 `NULL`，改的是已经挂上的那个超级块的选项，不是再挂一个。所以 `Type=` 变了不是 reload 能兑现的事（超级块不会换），报 `drift` 加一行 WARN，留给 stop 加 start；`remount` 在 `Options=` 里被丢弃（加载层已经这么做），MS_REMOUNT 在这棵树里只有这一个来源。reload 失败不改状态：一个 remount 没成的 `.mount` 和 reload 之前一样是挂着的。

**关机时不看 `LazyUnmount=`**：`hs_mount_unit_stop()` 的第二个参数是关机覆盖（`hs_service_mount_stop()` 在 `shutting_down` 时置真），`EBUSY` 上一律允许 `MNT_DETACH`。理由在 §11.4：写 `no` 的单元不能让整台机器卡在 EBUSY 上，而那时已经没人能改配置。走了懒路径的记为 `detached`，不是 `ok`——报告里"卸掉了"和"先脱开、引用消失后内核收尾"不是同一句话。

**socket 和日志读的是挂载的词**：`hs_unit_state_name()` 把转移表的四个状态按 kind 读出来——`.mount`/`.swap` 是 `unmounted`/`mounting`/`mounted`/`unmounting`，其它 kind 仍旧是 `stopped`/`starting`/`started`/`stopping`。`status`、`list`、事件行和日志都走它，所以"日志说同一句话"这条还成立；转移表本身没动，这是读法，不是第二张表。`HS_MOUNT_OK` 的 reason 名是 `ok` 而不是 `mounted`：状态词已经说了 `mounted`，reason 再说一遍等于没说。`status <unit>` 这一行对 `.mount` 也就没有 `pid=`/`restarts=`：一个文件系统没有可 signal 的进程，也没有重启计数，把 `-1` 和 `0` 打出来是拿进程的词说"没在跑"，而它恰恰不是一个进程。行里留 `state`、`reason`、`install=` 三项（等着的单元再追加 `wait="…"`，那是 `hs_service_wait()` 的同一个词），形状由 `hs_ctl_unit_line()` 一处决定（`test-control` 的 `unit-line` 两种形状并排钉住）。事件行同理：`EVENT srv-data.mount mounted reason=ok` 到 reason 就结束，没有 `exit=`/`signal=`——`struct hs_event` 的 `has_process` 是这件事唯一的来源（`hs_service_announce()` 按 kind 填，`hs_ctl_reply_event()` 按它选两种形状），所以"一个挂载报了个退出码"在线上是看不见的，而不是被读的人忽略。

**`mounting` 和 `unmounting` 是状态词，不是事件**：状态机真的经过 `STARTING`/`STOPPING`——`hs_supervisor_start()` 第一步就是 `HS_EV_START`，所以这两个词不是空壳。但事件流只报落点（`started`/`stopped`/`failed`，与 service 同一条规矩），订阅者因此在线上看不到 `mounting`。这不是漏了一条事件：进入 `STARTING` 的那一刻 `reason` 还是上一代的，把 `reason=eperm` 挂到"正在挂"上，等于教读者把一次成功的重试读成失败。**内核调用搬进子进程之后这个窗口是真的**（`DeviceWait=` 或一个慢文件系统可以有几秒），`status` 和 `list` 在那期间读得到 `mounting`——`tests/integration/mount-async.sh` 就靠 `DeviceWait=` 撑开窗口来钉住这一点；事件流仍然只报落点，所以"开始了吗"要问 `status`，不是等一条事件。**service 的 `stopping` 反过来必须报**：按下 `stop` 的那一刻 `reason` 就已经是真的（`stop-requested`），没有"上一代的 reason"可以误导；而"它还在下去、花了多久"是客户端唯一问不到的东西——`status` 只在被问的那一瞬给一个词，事件流不给就永远补不回来。所以普通服务的停止路径在 `HS_EV_STOP` 之后立刻上报一次（日志与事件同一句），再由 reaped/超时/RunStop 的收尾报落点。这条缺口是另一个评审在同一批 CI 上顺带找到的：`status` 读运行时状态所以看起来一切正常，订阅者和日志却从 `started` 直接跳到 `stopped`。`tests/integration/subscribe.sh` 用一个忽略 SIGTERM 的单元撑开窗口钉住它（两个订阅者都要收到、顺序要对、日志要有同一句），`test-announce` 的 `events` 则钉住三条连报（`started`→`stopping`→`stopped`）；`mutate-round7.py` 的两条变异把"不上报"和"给 mount 也上报"都判红。`unmounting` 仍只出现在强制关机路径上：那一路先把每个单元写进 `STOPPING` 再发信号，那条事件说的是"它正在下去"，本身就是要说的话。

busy 的 umount 是 `unmounted` 加 `reason=ebusy`，**不是第五个状态**——"它还在挂着"和"我们说它不挂着"的区别由 reason 承担，多一个状态只会让每个读状态的地方多一个分支。

本节是契约：实现按它来，写歪了是代码错。

**`statx` 的结构体是我们自己写的**（`src/mount/mp.c` 的 `struct hs_statx`，`hs_static_assert` 钉住 256 字节）。理由和 `syscall(2)` 一样：glibc 把 `statx`、`STATX_*` 和 `STATX_ATTR_MOUNT_ROOT` 全藏在 `_GNU_SOURCE` 后面，而本树只取 `_POSIX_C_SOURCE`（§3.2）。它是 `include/uapi/linux/stat.h` 的布局，字段只增不改，所以断言大小是这里正确的检查方式；换成 "include 不到就退回设备号" 会把"这台机器答不了"和"这里没挂"合成同一个答案。

**语法**

```
# /etc/helmsman/srv-data.mount —— 全部键写在一处的样子，只有 What/Where 必填
[Mount]
What = /dev/disk/by-uuid/6f1c9a2e-…
Where = /srv/data
Type = ext4
Options = rw,noatime,nosuid
LazyUnmount = no
ForceUnmount = no
SloppyOptions = no
DirectoryMode = 0755
DeviceWait = 0
```

| 键 | 必填 | 类型 | 默认 | 说明 |
|---|---|---|---|---|
| `What=` | 是 | 字符串 | — | 设备、`UUID=`/`LABEL=`、伪 fs 的名字（`tmpfs`/`proc`/`sysfs`）、bind 的源路径 |
| `Where=` | 是（swap 除外） | 字符串 | — | 挂载点；必须与文件名一致 |
| `Type=` | 否 | 字符串 | 空 | 空则给 `mount(2)` 传 `NULL`，由内核按 `What=` 判断 |
| `Options=` | 否 | 字符串 | 空 | 逗号分隔，起手按 libmount 那张表拆成 flags + data |
| `LazyUnmount=` | 否 | 布尔 | `no` | `EBUSY` 时改用 `MNT_DETACH`；只影响 stop，不影响关机 |
| `ForceUnmount=` | 否 | 布尔 | `no` | 加 `MNT_FORCE`，只有 NFS 认 |
| `SloppyOptions=` | 否 | 布尔 | `no` | `yes` 时认不出的选项降级保留，而不是拒载 |
| `DirectoryMode=` | 否 | 模式 | `0755` | 只作用于新建的挂载点 |
| `DeviceWait=` | 否 | 时长 | `0` | 只在 `What=` 解析回 `ENOENT` 时重试，100ms 一次 |

四条例子，按真实用途写：

```
# 一个真文件系统，用 UUID 而不是 /dev/sdb1
[Mount]
What = UUID=6f1c9a2e-0d3b-4a71-9f55-2c7e1b0f8d44
Where = /srv/data
Type = ext4
Options = rw,noatime

# 内存盘：What= 就是名字，没有设备
[Mount]
What = tmpfs
Where = /run/scratch
Type = tmpfs
Options = mode=1777,size=256m,nosuid,nodev

# bind 一个文件：目标会被建成文件，不是目录
[Mount]
What = /run/helmsman/resolv.conf
Where = /etc/resolv.conf
Options = bind,ro

# swap：只写 What=，文件名由它转义
[Mount]
What = /dev/disk/by-uuid/… 
Type = swap
```

规则，每条都要在加载期成立：

- **节名 `[Mount]`**，与 `[Socket]`、`[Timer]` 同构：文件里出现哪个节就是哪种 kind，出现第二个 kind 的节在加载期报错（与现在 `socket_seen` 的判法一样）。
- **文件名 = `Where=` 的 `%XX` 转义 + `.mount`**：`/srv/data` → `srv-data.mount`，`/mnt/my data` → `mnt-my%20data.mount`。文件名与 `Where=` 不一致就报错，并把正确名字写进诊断（`helmsman-check` 离线也能查）。单元名是依赖里的引用（`Gate=`、`Ask=`），名字和路径各说各话时 `GatePath=` 就没有可靠的输入——反查已经落地（§7.1），它按的就是这个转义。
- **swap 用 `What=` 命名**（`/dev/sda2` → `dev-sda2.swap`），**写 `Where=` 是错误**：swap 没有挂载点，硬给它一个只会让人以为它挂在那儿。
- **键名只有一种拼写**：`What=`，不是 `what=`。我们自己加的键（`DeviceWait=`）用同一个形状，不因为"是自造的"就换成另一种风格。
- **`Where=` 必须绝对、已简化、不含 `.`/`..`/`//`、不含符号链接**，四条都在加载期查，**不静默规范化**。规范化一次就等于允许两个名字指向同一个挂载点，而名字是依赖的输入。
- **未知键默认报错**并给编辑距离建议（§5.3），`[Mount]` 不例外。**不做自动挂载，也不预留键**：`TimeoutIdleSec=`、`AutomountMinIdle=` 之类是未知键，直接报错——理由见 §2，要监听内核、维护超时卸载、处理占用竞态，复杂度远超收益。
- **没有 `TimeoutStartSec=`**：挂载是同步系统调用，唯一会等的地方是 `DeviceWait=`。给一个不等待的单元配超时，只会制造一条永远不成立的规则。
- **同步调用已经不在了**：start/stop 把 `mount(2)`/`umount2(2)` 交给 §10.0.3 第六类那个 helper——fork 一个子进程调同一个系统调用，errno 走管道回来，管理器留在循环里。多进程化的备选是"另起线程"，那在 PID 1 里会把信号语义弄成两套，不做。`mounting`/`unmounting` 因此是真实可观察的状态，客户端要等的那一个答复由 §10.0.3 的挂起表在落定时写回。
- **两个方向必须分开看**：客户端等待是契约（`start` 等到 `mounted`/`failed`），管理器等待才是缺陷。这条区分是 helper 的整个理由，写得乱一点就会退回同步。

**挂载途中到达的 `stop` 不能被丢掉**：`mount(2)` 在子进程里之后，`start` 与 `stop` 之间多了一个窗口——单元已经是 `mounting`、已经有一个子进程在问内核，此时 `stop` 到了。它既不能变成第二次系统调用（第一次还没决定"有没有东西要卸"），也不能被忽略：子进程可能已经把挂载做成了，而一个 `stopping` 的单元手里握着一份没人会卸的挂载，是这棵树里唯一**不收敛**的状态——挂载结果回来时必须走 `HS_EV_STARTED`，而 `STOPPING` 下这条事件非法、状态不动，`settled` 永远不成立，等 `stop` 的客户端还会被当成成功答复（`hs_ctl_on_settled` 对 `WAIT_STOP` 只看落定）。所以 `hs_service_mount_stop()` 在子进程在飞时记下 `mount_stop_pending` 并回 `-EINPROGRESS`，由答复的处理者接手：挂载失败 → stop 直接成立（`STOPPED`，reason 仍是"start 为什么失败"，那才是下一次 `status` 该说的话，而不是编一个 stop 的理由）；挂载成功 → 立刻转成一次 unmount，仍是同一个子进程机制，只是第二次。`hs_supervisor_settled()` 把 `mount_helper` 与 `mount_stop_pending` 都算作"没安静"——那是一个活着的孩子，和一件还没做的事。强制关机（§11.4）里的"现在停"必须包括它：`mount(2)` 打在一个坏掉的服务器上永远不返回，是唯一能活过所有超时的子进程，`hs_supervisor_shutdown_force()` 对它 `SIGKILL` 并清掉 pending——机器都要下去了，那份挂载由 §11.4 的 mountinfo 路径卸，不再需要这个单元去卸。**一次收敛要答复所有等这个单元的连接**：等答案的不是"那个客户端"，是表里所有还在等这个名字的连接。`start` 在飞时管理员敲 `stop`，就有两个；而收敛只发生一次，落定回调只被叫一次。所以答复是一个 drain（走完表、每个匹配者各答一次），不是一个查找（找到第一个、答完返回）——后者留下的那个连接会一直握着，状态机全程正确、单元也真收敛了，坏掉的只有客户端，看起来像机器死了。drain 还要照顾 restart：`HS_CTL_WAIT_RESTART` 的等待者会把自己的意愿改成 `START` 再起一次，如果那次又回 `-EINPROGRESS`（第二次卸载/挂载在飞），它必须**留在表里等下一次收敛**，且不能在同一次走表里被再取一次——按索引走、不回头，就是这条的边界。`tests/integration/mount-async.sh` 的"两个客户端同时等"一行钉住它（回到"只答第一个"，那一行红）。

`tests/unit/test-mount-supervise.c` 钉住这条：经 supervisor 起停、跑到落定，断言状态是 `STOPPED`、挂载点判据归零；把 pending 那一行删掉，它会在 10 秒看门狗上红，报"卡在 unmounting 且挂载还在"。
- **没有自动重试，恢复要一次显式 `start`**：挂载失败之后不重试。`DeviceWait=` 负责"设备可能晚到"这一种，而且只对 `ENOENT`、有上限；`EPERM`/`ENOTSUP`/`EBADTYPE`/`EACCES` 不会因为再等一会儿而消失，重试只是把"配置错了"重复成"配置错了 N 次"。`Restart=` 是**进程生命周期**策略——进程退出、按退出原因决定要不要再拉起、`restart_interval` 控制节奏——挂载没有进程可退出，复用它等于让管进程的策略去管资源操作。让无进程单元进重启循环，得先回答：重试窗口里单元是 `stopped` 还是 `starting`？依赖方在那段时间看到的是什么？手动 `stop` 能不能取消重试、关机时谁撤销它？重试期间别人已经把挂载点挂上了（adopt 的上位情形）算谁的？连续失败如何影响依赖它的服务？这些答案凑起来是一套新的生命周期机制，不是一次扩展。**`.swap` 同一条规则**：`Type=swap` 走 `swapon(2)`，它也没有进程，`[Mount]` 段不能因为 `Type=` 不同就有两条重试语义。加载期已经把这条路封住：`.mount`/`.swap` 里出现 `[Service]` 段是错误（`Restart=` 属于它），所以"写了 `Restart=` 却被静默忽略"这种半吊子状态不会出现。
- **`Options=` 里写 `remount` 时丢弃并 WARN**：reload 才是 remount 的唯一来源（理由见下）。

**判定分两层，别让一层替另一层回答。** 布尔问题"这个目录是不是挂载根"用 `statx`；"挂的是什么、参数是什么、还在不在"用 `/proc/self/mountinfo`。systemd 262 就是这么分的：`is_mount_point_at()` 用 `statx(AT_NO_AUTOMOUNT|AT_STATX_DONT_SYNC, …, STATX_ATTR_MOUNT_ROOT)`，而 mount 单元自己的状态全部来自 mountinfo（`MOUNT_PROC_IS_MOUNTED` / `JUST_MOUNTED` / `JUST_CHANGED`）。前者便宜、不碰网络；后者是唯一能说出"别人把它 remount 成只读了"的地方。**两种做法问的不是同一个问题，把它们对立起来才是翻车的方式。**

判据 `hs_mount_point(path)` 照抄 `is_mount_point_at()` 的三条：`AT_NO_AUTOMOUNT`（判挂载点不该顺手触发 automount）、`AT_STATX_DONT_SYNC`（不为一个布尔值去网络上等，NFS 上这一步真会卡住）、以及"与 `/` 是同一个 inode 也算挂载点"（chroot 里 `/` 不是挂载点）。

| 做法 | 答对什么、答错什么 |
|---|---|
| `statfs` 的 `f_type` | 对 S1–S4 是对的：那四处问的本来就是"这里是不是真的 procfs/sysfs/tmpfs"，`mounted_as(path, MAGIC)` 答得准。对任意 `Where=` 就错了——bind mount 与父同一文件系统，判"没挂"，于是挂第二层；overlay、同一 ext4 挂两个点同样 |
| `st_dev` 与父比较 | bind mount 能对上，但分不开"挂载根"与"同一 fs 下的普通子目录" |
| 只用 mountinfo 做路径字符串相等（faro 的 `is_mount_point()`） | 答得出"表里有这行"，但要求调用方自己实现路径等价（`//mnt/x`、尾斜杠、`./`、八进制转义），而且**没做配套约束**。systemd 用 mountinfo 时明写了必须禁止 `Where=` 里的符号链接，否则"mountinfo 里的记录我们就认不出来了"——判据和约束是配套的，抽走一半就漏 |

`STATX_ATTR_MOUNT_ROOT` 要 5.8（`statx` 本体 4.11）。5.8 以下不是"没有判据"：**退回 mountinfo 精确匹配**（逐行解码后逐字节比较，与后文的参数读取共用同一个解析器）并打一行 WARN。这条退路本来就存在，因为参数比对已经在读 mountinfo；拒绝启动没有意义。

- **`Where=` 里出现符号链接就拒载**（`reason=symlink`），理由不是"路径写法无穷"而是 systemd 那句：参数比对要靠 mountinfo 认得出名字，链接一进来，名字与内核记的就不是同一个。不替运维 `realpath`——那是在启动路径上做一次静默的路径改写。
- **建挂载点：打开父目录、只建最后一级，并按 bind 源的类型决定建目录还是建普通文件**。systemd 的 `mount_enter_mounting()` 用 `chase_and_open_parent(where, CHASE_PROHIBIT_SYMLINKS|CHASE_MKDIR_0755)` 拿到父 fd，再 `make_mount_point_inode_from_mode(fd, fn, is_dir(p->what) ? S_IFDIR : S_IFREG, DirectoryMode=)`，`-EEXIST` 直接忽略。三件事我们照做：父不存在就 `enoent` 失败（绝不 `mkdir -p`，它会把 `What=` 写错的错误藏进一棵新建的目录树）、bind 一个文件时目标建的是**文件**、`DirectoryMode=` 默认 `0755`。faro 的 `do_mount()` 无条件 `mkdir_p(where)`，bind 单个文件必然失败，而且失败前先在 `/etc` 里造出一个 `resolv.conf/` 目录。
- **挂完回问一次，两步**：`mount(2)` 返回 0 之后先 `hs_mount_point()`，再确认 mountinfo 里有这一条（拿出来顺便比对 `what` 与 `fstype`）。fuse 的坑就在这里：systemd 为 #17617（fuse.sshfs 挂上又撤掉）专门加了 `MOUNT_MOUNTING_DONE` 回退，"回到 mounting，等 `SIGCHLD` 再判失败"。我们没有子进程可等，所以这两步就是同一个坑的另一半解法，代价是一次 `statx` 加一次 mountinfo 查找。不做这一步，"成功"是内核在 `mount(2)` 返回那一刻说的，不是我们核过的。
- **收养来的挂载，`stop` 照样卸掉它，包括不是我们挂的那一份**：`Where=` 上已经有一份参数相符的挂载时我们说 `mounted(already)`，把它当成自己的边界；`stop` 按 `Where=` 卸，不问它是谁挂的。systemd 同样只看路径。这不是漏洞，是"单元的名字就是这条路径"的直接后果，但它会让人意外：管理员手工 `mount /srv/data`，恰好有个 `srv-data.mount` 且参数一致，`helmsmanctl stop srv-data.mount` 就把它卸了。要留住它就别让单元管这个路径——加载期强制"名字 = `Where=` 的转义"正是为了让这件事在加载时就摆明。反过来，`stop` 之后的 `unmounted` 也不等于"这里的东西都还原了"：我们只摘自己这一层，下面若还叠着别人的挂载，它还在。
- **先问再挂（adopt），但 adopt 要比参数**：start 时判据成立 → `mounted`，`reason=already`；若 mountinfo 里的 `what`/`fstype` 与单元不符 → `mounted(drift)` ＋ 一行 WARN，**不自动 remount**。systemd 遇到 `JUST_CHANGED` 也只在 reload 时才 `mount_enter_remounting()`，启动路径不与运维抢方向。
- **stop 时判据不成立就是 `unmounted`**，不是错误。`umount2` 的 `EINVAL`/`ENOENT` 同理算成功（与 §11.4 同一条理由：已经没了就是我们要的结果）。
- **卸载：普通一次，懒一次，强制是个单独的开关**。`umount2(where, 0)`；`EBUSY` 且 `LazyUnmount=yes` → `MNT_DETACH`，否则 `failed(ebusy)`。`ForceUnmount=yes` 加 `MNT_FORCE`（只有 NFS 认这个位，别的文件系统会回 `EINVAL`，照实记）。systemd 对应 `LazyUnmount=` / `ForceUnmount=` → `umount -l` / `-f`，键名与语义一致，只是我们走系统调用。EBUSY 时不猜"谁占着"：`/proc/*/mountinfo` 不是可靠的反向索引，写 `EBUSY` 比写一个猜出来的 pid 好。**关机路径（§11.4）不看 `LazyUnmount=`**，一律允许 DETACH 兜底——否则一个写 `no` 的单元能让整台机器卡在 EBUSY 上，而那时已经没人能改配置。
- **`Where=` 就是身份**：两个单元写同一个 `Where=` 在加载期拒绝，不放到运行期抢占。叠两层是 §11.4 里"唯一能错得看不出来"的那件事，源头拦住比事后核对便宜。
- **fstab 挂出来的东西注册成 mount 单元**（§10.5.1）：S5.5 读 fstab 挂一遍，生成器随即把同一份文件的每一行写成单元，起点是"已经挂着"，所以单元的第一句话是收养（`mounted(already)`），不是再挂一次。这不是两套记账：单元不记自己挂过什么，它每次都问内核（§10.5 的判定两层），生成器只是把文件的每一行翻译成依赖能引用的名字。fstab 里 `noauto` 的既不进 S5.5，也不变成单元。
- **swap 是同一个 kind，不是第五种**：`Type=swap` 走 `swapon(2)`/`swapoff(2)`，判据不是路径而是 `/proc/swaps` 里有没有这个 `What=`（`is_swap`）。同一个理由：问机器，不问我们的记账。
- **`DeviceWait=` 有界且只重试 `ENOENT`**：100ms 一次，上限即此值，到点 `reason=enoent`。`EACCES`、`ENOTBLK` 重试没有意义，等下去只是把"设备没来"说成"设备很慢"。faro 的 `device_wait_sec*10` 是同一个形状，这里把"只对 ENOENT"写明。
- **不走 `mount(8)`，直接 `mount(2)`**：systemd 是 `exec MOUNT_PATH`（`/usr/bin/mount`）拼命令行，`-s` 对应 `SloppyOptions=`、`-w` 对应 `ReadWriteOnly=`。我们 exec 外部 helper 的代价是错误只能从文本里猜 errno，而 PID 1 起进程的每一处都要有所有者（§10.0.3）。所以这一层是**明确偏离**，代价照收：`SloppyOptions=` 由我们自己实现（认出不了的选项不拒载、降级保留），`-O no_netdev` 这类 helper 过滤器要自己写（S5.5 已经有一份）。
- **命名转义只有一份实现**：`Where=/mnt/a b` 的单元名走 `%XX`，和 cgroup 的 `leaf_name()`（`src/service/cgroup.c`，现在是 `static`）是同一套规则——做 mount 时把它提成一个公共函数，两个调用方，不留第二份。faro 在 mount 用 systemd 的 `\x20`、在 cgroup 用另一套，同一棵树两套方言——`GatePath=` 现在真的在反查 `Where=`（§7.1），省下的正是那两个解码器。

**进字段表的方式**：九个键都进 `src/unit/field.c` 的 `[Mount]` 段，全部使用现有的 `hs_field_kind`（`STRING`×4、`BOOL`×3、`MODE`、`DURATION`），不新增种类；"文件名与 `Where=` 一致"放在加载器的语义检查里，`helmsman-check --fields` 一行不用改。

**选项解析用表，不用 if 链**：`{name, id, mask, invert}`，解析时先 `flags &= ~mask` 再按 `invert` 置或清。这个形状不是我们发明的，是 libmount 的 `MNT_LINUX_MAP`（systemd 的 `mount_option_mangle()` 就是 `sym_mnt_get_builtin_optmap(MNT_LINUX_MAP)` 后按 `ent->id`/`ent->mask`/`MNT_INVERT` 套用；没有 libmount 时它直接回 `-EOPNOTSUPP`）。我们 dlopen 不了也不该要这个依赖，所以是把同一张表静态复刻一份，约 45 行数据、零分支。成对的选项必须共用同一个 mask，否则顺序就有了意义：`noatime`/`relatime`/`strictatime` 是同一个问题的三个答案，共用一位掩码（`noatime` 只置 `MS_NOATIME`，**不**顺手置 `MS_NODIRATIME`——内核见到 `noatime` 就已经不更新任何 atime，多置一位只会让它在随后的 `relatime` 里活下来）；`nodiratime`/`diratime` 是另一个问题，只清自己那一位；`atime` 一次清掉三个答案加 `nodiratime`；`ro`/`rw` 共 `MS_RDONLY`；`lazytime`/`nolazytime` 共 `MS_LAZYTIME`；`mand`/`nomand` 共 `MS_MANDLOCK`。`defaults` 一次清 `RDONLY|NOSUID|NODEV|NOEXEC|SYNCHRONOUS` 五位。未知但带 `=` 的选项原样进 `data`（tmpfs 的 `mode=1777`、ext4 的 `errors=remount-ro` 靠这条），`x-` 前缀丢弃（大小写不敏感，与 systemd 一致）。

- **认不出的选项要拒载，不要静默丢**：`nosymfollow` 在 5.10 以下不存在，静默丢掉等于给了运维一个比他要求的更宽的挂载。不带 `=` 的未知选项一律 `failed(badopt)`；带 `=` 的才当数据交给内核。
- **`options=remount` 只有 reload 一个来源**：reload 走 remount，`options=` 里写 `remount` 丢弃并打 WARN。systemd 是无条件 `strprepend(&opts, "remount,")`，于是 `Options=remount` 会拼出 `remount,remount`——它靠 `mount(8)` 容忍。我们不走 helper，容忍不是我们能借的，所以必须自己定来源。

**四态 + reason，不加第五态**：`unmounted → mounting → mounted | failed`，stop 走 `mounted → unmounting → unmounted`。`reason` 取 `already`/`symlink`/`badtype`/`enoent`/`ebusy`/`eperm`/`eio`/`badopt`/`notmounted`/`enotsup`/`detached`/`nospawn`。`nospawn` 是"这次调用没到达内核"：helper 起不来（八个槽满了，或 `fork` 失败）。它和 `eio` 分开，因为 `eio` 说的是"孩子跑了但没说话"，把两者合成一个词，就让"进程资源不够"和"内核怎么答的"再也分不开——而 `status` 读的正是这个词。`failed` 必须带 reason：挂载失败的信息量在 errno 和"卡在哪一步"上，不在"失败"两个字上。

**四态落在哪里**：`.mount` 不往状态机里加状态，四态是既有状态机的读法——`unmounted` 是 `stopped`，`mounting` 是 `starting`，`mounted` 是 `started`，`failed` 是 `stopped` 带一个非 `ok` 的 reason。reason 单独一个枚举（`enum hs_mount_reason`，`include/helmsman/mount.h`）而不是塞进 `hs_stop_reason`："挂载失败在哪个 errno 上"和"服务为什么停"是两个问题，混成一个枚举会让两边都得容纳对方的取值。`hs_service_announce()` 因此对 `.mount` 发挂载的 reason，事件流里 `failed(busy)` 的括号里就是它。

**内核调用在子进程里**：start/stop 的 `mount(2)`/`umount2(2)` 由 helper 子进程执行（§10.0.3），管理器不阻塞，`mounting`/`unmounting` 是真实窗口。父进程仍然做全部判断——adopt 比对、挂载点、`DeviceWait=` 的预算都记在单元上，子进程只执行并报告 errno。`DeviceWait=` 期间不再有"事件循环不转"这件事：它在子进程里睡，PID 1 照常处理 epoll 与 SIGCHLD。代价换成两条：一次 fork，以及"客户端等、管理器不等"这条必须在应答路径上一直成立。

**出处**（只借形状）：S5 那三段 `ro → fsck → rw` 的次序、`rshared`、`-O no_netdev` 的过滤来自 Artix 的 `dinit-rc` 单元图，它自己的 `fsck` 脚本头标着来自 Chimera Linux（q66）；`statx(MOUNT_ROOT)` 判据的三个标志、`chase_and_open_parent` + 只建最后一级 + 按 bind 源建目录或文件、`LazyUnmount=`/`ForceUnmount=` 的语义来自 systemd 262（`src/basic/mountpoint-util.c` 的 `is_mount_point_at()`、`src/core/mount.c` 的 `mount_enter_mounting()`）；选项表的形状来自 libmount 的 `MNT_LINUX_MAP`（`src/shared/mount-util.c` 的 `mount_option_mangle()`）；fstab 导入、`x-systemd.*` 忽略、`DeviceWait=` 与 shutdown 时的 EBUSY 兜底来自 faro；`prepare` 的三个动作（remount / 成 `ro,rshared`，然后 proc/sys/dev/pts/shm）与 `mnt try|is|umount` 的动词划分来自 Chimera 的 `early/helpers/mnt.cc`。**两处明确偏离 systemd**：不 exec `mount(8)`/`umount(8)` 而是直接系统调用（理由见上），以及 `remount` 只留 reload 一个来源。代码是新写的。

---

### 10.5.1 fstab → `.mount` 生成器：dinit 的形状，不是 autofs

`src/boot/fstab-units.c`。这是 systemd 的 `fstab-generator` 那一半，也是 dinit/OpenRC 的那一半——**由 init 读 fstab，为每一行造一个单元**，差别只在 dinit 把它们写进内存、systemd 把它们写进 `/run`；我们走前者，用 `hs_supervisor_load_text()` 进正规加载路径（字段表、诊断、kind 判定、`helmsman-check` 全都照旧，没有第二条解析器）。

**明确不是 autofs。** 不做 `.automount`、不做 `TimeoutIdleSec=`、不在打开路径时按需挂载：那要监听内核消息、维护超时卸载、处理"有人正要 `open()` 而你要卸"的竞态，复杂度远超收益（§2 已拒绝，§10.5 的键表里这些名字按未知键报错）。

时序上它站在 S5.5 之后：

```
S5.5  mount(2) 每一行 fstab            ← 已经在做
  ↓
生成器 每行 → 一个 .mount 单元文本     ← 本节的
  ↓
run_units()  AtBoot= 的单元过闸门    ← 已有的唯一启动路径
  ↓
mount(2) 之前先问 hs_mount_unit_prepare()
        └ 已经挂着 → mounted(already)，一次系统调用都不发
```

第三行是关键：**生成器不挂任何东西**。它只把"文件里有这一行"翻译成"这个单元存在"，挂载这件事仍然是 mount 单元的 start 做的事，而 start 的第一句就是"这里已经挂了吗"（§10.5 的 adopt）。于是同一次开机里 S5.5 挂完、单元收养，`mount(2)` 一次也不重复——`tests/integration/fstab-units.sh` 第 1 格断言的是 `/dev/shm` 在 `mountinfo` 里的 mount id 前后不变（换 id 就是又挂了一层），而不是日志里某一句话的措辞：源名和类型是否一致由宿主机决定，id 由内核决定。

**一行什么条件才会变成单元**：与 S5.5 的过滤完全同一套判据（`hs_fstab_skip_reason()`），因为两处要回答的是同一个问题。`/` 归 S5、`swap` 归 swapon、`noauto` 是文件自己说的"不是现在"、`_netdev`/nfs 等网络文件系统此时还没有网络、`/proc` `/sys` `/dev` `/run` 归 S1–S4。跳过都留一行 INFO，说明是哪一条理由跳的——静默跳过会让"我的 fstab 为什么没生效"变成一次考古。

**单元名 = `Where=` 的转义 + `.mount`**（`hs_unit_name_escape()`，与文件名、cgroup 叶子名同一份实现）。名字来自路径这件事是加载期强制的（§10.5），生成器只是遵守它：所以生成出来的单元名与手写文件名能被同一套规则认，`GatePath=/dev/shm` 也就能找到 `dev-shm.mount`（第 2 格）。

**单元文本只写四行**：`[Unit] Description=`、`[Mount] What= Where= Type= Options=`。没有 `[Install]`——单元存在是因为那一行存在，不是因为被 enable 过；`AtBoot=` 默认 yes 就是"开机挂上"，不另造开关。也没有 `TimeoutStartSec=`（§10.5 已说明挂载没有可等的东西）。

**子挂载点先要父单元**：`/mnt/data/sub` 生成的单元带 `Gate=mnt-data.mount` 与 `Order=after mnt-data.mount`，父级取路径前缀最长的那一条。S5.5 早就这么做了（父挂失败时"`/mnt/nofail/child` 坐在 `/mnt/nofail` 下面"直接跳过）——单元是各自启动的，没有人告诉它这条前缀关系，它就会把子文件系统挂到本该被父文件系统盖住的那个目录上。第 5 格用一台不存在的设备证明：父挂失败，子单元记 `not started, a requirement failed`，一次 `mount(2)` 都不发生。

**一行坏掉不拖累别的行**：`hs_supervisor_load_text()` 拒绝一行时，诊断按行号打出来，生成器记下最差返回值、继续下一行。整台机器因为 fstab 里一条写错的 `Options=` 就少挂 `/var` 是不可接受的——这条与 S5.5 对单个 `mount(2)` 失败的处理同一条规则。

**哪里会读这个文件**：真 PID 1 且自己的 boot 跑过时读 `/etc/fstab`（给了 `--root` 就加前缀）；否则只有显式 `--fstab=PATH` 才读。`--allow-non-pid1` 单独一个开关**不许**碰 `/etc/fstab`：那会把宿主机的挂载点变成单元，再挂进宿主机的树——测试管理器唯一不能做的事就是这个。

**关机**：§11.4 的 mountinfo 路径仍然按逆序卸载，单元自己的 stop 也会卸它那一层；谁先到谁卸，后到的看到"已经没了"就记 `unmounted`（§10.5：`EINVAL`/`ENOENT` 算成功）。两处都不猜，都问内核，所以顺序不影响结论。

**测试**：`tests/integration/fstab-units.sh` 四格，`tools/mutate-fstab-units.py` 两条变异全部被抓（`unit-name-not-derived-from-where` 让名字不再来自 `Where=`，加载期就拒；`generator-ignores-the-skip-reasons` 让 `noauto` 和 `/proc` 也变成单元）。夹具里每一行都指向一个**已经存在**的挂载点，所以这套测试在容器里以 root 跑也不会真挂任何东西——一个测试若需要特权才能证明"没有挂第二次"，它证明的东西就不该被这样证明。

## 11. 早期启动

只在 PID 1 模式下执行；`--supervise` 跳过；`--early-boot` 可在普通进程中强制走一遍用于测试。

### 11.1 四步式阶段机

每个阶段四步：**precheck → execute → verify → record**。结果是 `COMPLETE` / `SKIP` / `FATAL` / `DEFER`（还不能跑，等后面的阶段）。

进度写 `/run/helmsman/boot-stage`（每行一个已完成的阶段 id），re-exec 时据此续跑。

阶段表是数据，不是 switch：

```c
static const boot_stage_t stages[] = {
    { '0', "console",  s0_pre, s0_exec, s0_verify, /*skip_in_container=*/false },
    ...
};
```

### 11.1.1 落地结论（M4 第一刀：S0–S4）

- `src/boot/virt.c`：容器与 PID 1 判定，按 §12.1 的顺序，六个探测点各自读一个路径。全部接受 `root` 前缀，所以单测能用临时目录造出每一种组合，不需要真的进容器。`chroot` 用 `/proc/1/root` 与 `/` 的 inode 比较；`initrd` 看 `/etc/initrd-release`。
- `src/boot/stage.c`：阶段机。`pre` 返回 1 = 已经是目标状态（记 SKIP），2 = 现在还做不到（`DEFER`，不落盘，整个表跑完后重试一次），`<0` = FATAL，`exec`/`verify` 同理。进度写 `/run/helmsman/boot-stage`（每行一个 id，**整行比较**，`S5` 不会让 `S5.1` 看起来已完成），重跑时按它续跑。失败写 `/run/helmsman/boot-failure.log`，一行 `阶段: 原因, errno N`。
- `src/boot/sys.c`：S0 console、S1 proc、S2 sys、S3 dev、S3b devpts、S3c shm、S4 run。每个阶段先问内核"是不是已经这样了"（`statfs` 的 `f_type`），所以容器里自然变成 skip，不需要一个"我在容器里"的开关。挂载一律 `mount(2)`。
- **`DEFER` 与 `S0` 的永久跳过**：早先 `S0` 在 `/dev/console` 打不开时返回"跳过"，而跳过也被记进进度文件——于是"`/dev` 还没挂（S3 才挂 devtmpfs）"被永久固化成"console 已处理"。现在缺 console 返回 `DEFER`：不记录、整表跑完后重试一次，仍然做不到就只打一条警告、依旧不记录，下次启动再试。`S0` 的跳过条件同时收紧为"**标准输出已经是这个 console**"（`st_dev`/`st_ino` 比对，不是 `isatty`），`verify` 也按身份比对——console 是串口还是测试树里的普通文件都成立。
- **进度文件必须活过 `S4`**：进度写 `/run/helmsman/boot-stage`，而 `S4` 会在 `/run` 上挂 tmpfs，把 `S0`–`S3` 的记录连同目录一起盖住。阶段表因此多了一个 `replaces_progress_fs` 标记（只有 `S4` 置位）：挂载前把文件内容读进内存，挂载成功后写回并**读回比对**，不一致就报警；`S4` 自己的记录在写回之后追加。整趟跑完之后再把该文件**读回来**打成一行 `boot progress: S1 S2 S3 … S8 S0`——那条比对只在 `S4` 那一刻说话，而这一行说的是"启动结束时 `/run` 上真的还在"，`tools/qemu-boot.sh` 按顺序断言它的前缀（真内核，见 TESTING）。行首是 `S1` 不是 `S0`：`S0` 会 `DEFER` 到第二遍（见上一条），所以它写在最后。挂载失败则不写回——那次挂载没发生，旧文件仍然是事实。
- **`S4` 只在 `/run` 还不是 tmpfs 时挂载**：旧逻辑是"`/run/lock` 不在就挂"，于是在 `/run` 已经是 tmpfs、只缺一个目录的情况下会再挂一层，把已有内容（包括进度文件）盖住。现在先判 `f_type`，是 tmpfs 就只补 `/run/lock`(01777) 与 `/run/helmsman` 两个目录。
- **PID 1 检查在一切之先**：`main.c` 里 PID 1 判定已提到容器检测与 `--early-boot` 之前。非 PID 1 且没给 `--allow-non-pid1` 的进程现在在任何 `mount(2)` 之前就退出，`helmsman --early-boot` 不再"先挂载再拒绝"。
- **`--early-boot` 的挂载边界**：即使有 `--allow-non-pid1`，只要不是 PID 1、不在容器里、mount namespace 与 PID 1 相同、又没有给 `--root=`，就直接拒绝——普通进程在宿主上跑阶段机会把 `/proc`、`/dev`、`/run` 挂到它运行的那台机器上。判定集中在 `hs_virt_may_mount_root()`（纯函数，真值表有单测），命名空间比较用 `/proc/self/ns/mnt` 与 `/proc/1/ns/mnt` 的 inode。
- `main.c`：`--early-boot` 走一遍阶段机再继续；`--root=PATH` 把整棵树挪到临时目录，是测试入口。**阶段失败不退出**：记录、打一行、继续启动服务——没有 `/proc` 的系统是坏的，但一个什么都不启动的系统更坏。
- 尚未做：S7 seed、S9 services 的显式阶段（交棒仍在 `main.c` 里，见 §11.1.2）、recovery 入口、console 菜单。

### 11.1.2 落地结论（M4 第二刀：S5–S8）

- 文件按"这件事是什么"切：`mounts.c`（root ro / root rw / cgroup2）、`fsck.c`（S5.1）、`fstab.c`（解析 + 排序 + S5.5）、`ids.c`（machine-id、hostname）、`internal.c`（`hs_boot_path`、`mkdir -p`、带期限的子进程）。`sys.c` 只留下 S0–S4 和整张表。
- **机器级操作在 `--root=` 下一律让路**：remount `/`、fsck、cgroup2 是对机器的动作，`--root=tree` 时 pre 直接返回 SKIP。所以测试树里的启动不会去动宿主机的 `/`，也不会把 cgroup2 挂到别人的树上。
- **fstab 解析是纯函数**：`hs_fstab_parse` / `hs_fstab_order` / `hs_fstab_mount_flags` 只吃文本、只吐计划，所以在一台不允许挂载的机器上也能把"排序、重复、转义、noauto、nofail、_netdev"全部测掉。
- **重复挂载点折叠为最后一条**（与 fstab(5) 对 `/` 的规则一致）：同一挂载点挂两次是把一个文件系统套进另一个里面，比"配置写重了"严重得多。
- **排序按挂载点深度，其次按路径**：父在前、子在后，`/a` 先于 `/a/b`，同级按字典序，保证计划可复现（日志对比才有意义）。
- **父挂载点失败，子挂载点不挂**：`/mnt/a` 挂了但没挂上，`/mnt/a/b` 再挂就会落在缺失文件系统下面的那个目录上——表面上"挂成功了"，实际上把它藏起来了。所以失败过的挂载点记一份名单，之后凡是它的子孙一律 WARN 跳过（排序已经保证父在前，所以名单只需往下传）。这是 systemd 用 `Gate=`/`Order=after ` 在 mount 单元之间表达的同一件事，在一次性 pass 里就是这行记录。
- **`/proc`、`/sys`、`/dev`、`/run` 由 boot 自己管，fstab 说了也不算**：往 `/proc` 上挂一个 tmpfs 不是挂载，是把机器弄坏——之后每次读 `/proc/mounts` 读到的都是别人的目录。这四个路径上出现条目直接 WARN 忽略。**只认精确路径**，`/dev/shm`、`/run/user` 这类子路径照挂（S3c 自己就挂 `/dev/shm`）。
- **`swap` 那行的挂载点是 `none`**：fstab(5) 写的是 `UUID=… none swap sw 0 0`。曾经因为"挂载点必须绝对路径"把每一行 swap 都算成"格式坏掉的行"，既报错了该报的 notice 又没报出来。现在 `none` + `swap` 是合法条目，解析通过、S5.5 记一条 notice 跳过。
- **`noauto` 只在文件里待着**：连挂载点目录都不建，因为"建了但没挂"会让后面的服务以为目录可用。
- **`nofail` 之外一条失败就是阶段的失败**：一台少了 `/var` 还在跑的系统，比一台停下来告诉你为什么的系统更糟。`nofail` 记 WARN 继续。
- **网络文件系统（`_netdev` 或 nfs/cifs/9p/ceph/…）早期不挂**：那时没有网络，`mount(2)` 会卡住或失败。现在只记一条 notice，等有了网络阶段再挂（`faro` 是延后到 `start_fstab_network_mounts`，helmsman 还没有网络阶段）。
- **swap 条目不动**：`swapon` 是另一件事（关机侧也要成对处理），S5.5 只记一条 notice。
- **`/` 条目归 S5**，S5.5 跳过；`is_mount_point()` 用"设备号与父目录不同"判断（findmnt 的规则），已挂载的跳过——重挂一层比不挂更坏。
- **fsck 的三个前提都来自文件**：`passno≠0`、`what` 是绝对路径、`stat` 出来是块设备、`fsck.<type>` 在 `/sbin`、`/usr/sbin`、`/bin`、`/usr/bin` 之一可执行。`UUID=`/`LABEL=` 需要解析器，早期启动不做，记 notice 跳过。退出码 0/1 接受，2（"修好了但该重启"）不接受——那会带着一个仍是坏的 root 继续启动。期限 10 分钟，超时 SIGKILL 并 FATAL。
- **先问 fstab，再问是不是机器根**：`--root=` 的树不该为了"检查根"打一条与自己无关的 notice；顺序反过来日志更干净，行为不变。
- **machine-id 双写**：`/etc/machine-id` 有效（32 位小写十六进制）就跳过；否则生成一个写 `/run/machine-id`（0444，本次启动的权威），再尝试写 `/etc/machine-id`——写不进去只警告。已经存在 `/run/machine-id` 也算有 id，所以崩溃后重跑不会换 id。
- **hostname 只按文件设**：没有 `/etc/hostname`、文件为空、名字超过 64 字节都不动内核的默认值。`sethostname` 在 glibc 里藏在 `_DEFAULT_SOURCE` 后面，本项目不放开特性级别（§3.2），因此原型在 `ids.c` 里自己声明一行。
- **`/dev/pts` 由 S3b 自己建**：S3 可能已经把一个新的 devtmpfs 挂到 `/dev` 上，而 devtmpfs 里没有 `/dev/pts`；一次真机启动（QEMU，`tools/qemu-boot.sh`）里 `mount("devpts", "/dev/pts", …)` 就这么回了 `ENOENT`。凡是"挂在 `/dev` 下面"的挂载点，目录一律由阶段件创建，不假设镜像里那个还在（`/dev/shm` 同理）。
- **`sethostname`/`s5_verify` 这类只能读的函数才是可测的一半**：`verify` 只读 `statfs`/文件，任何机器上都能跑；`exec` 会真挂载/真改状态，在无权限的 CI 里只验证"返回 0 就一定 verify 通过"这条规则。

### 11.2 阶段

| 阶段 | precheck | execute | verify |
|---|---|---|---|
| S0 console | 标准输出不是 `/dev/console`（缺失则 DEFER） | 打开并 dup2 到 0/1/2 | fd 1 与 `/dev/console` 同一 inode |
| S1 proc | `/proc` 不是 procfs | `mount proc` | 读 `/proc/self/stat` 成功 |
| S2 sys | `/sys` 不是 sysfs | `mount sysfs` | `/sys/kernel` 存在 |
| S3 dev | `/dev/null` 不可开 | `mount devtmpfs` | `open("/dev/null")` 成功 |
| S3b devpts | `/dev/pts/ptmx` 不存在 | `mount devpts mode=0620,gid=5` | `ptmx` 存在 |
| S3c shm | `/dev/shm` 不是 tmpfs | `mount tmpfs mode=1777` | `stat` 为目录 |
| S4 run | `/run` 不是 tmpfs，或是 tmpfs 但缺目录 | 只在非 tmpfs 时 `mount tmpfs mode=0755`；补建 `/run/lock`(01777) 与 `/run/helmsman` | 两目录存在；进度文件跨挂载保留 |
| S5 root-ro | root 非只读（`--root=` 则 SKIP） | remount ro | `statfs` 报只读 |
| S5.1 fsck | fstab 的 `/` 条目 passno≠0 且 `what` 是块设备且 `fsck.<type>` 存在（`--root=` 则 SKIP） | fork+exec `fsck.<type> -a DEV`，10 分钟期限 | 退出码 0 或 1 |
| S5.2 root-rw | root 是只读 | remount rw（保留其余标志） | `statfs` 报可写 |
| S5.3 cgroup | `/sys/fs/cgroup` 不是 cgroup2（容器里 SKIP） | `mount cgroup2 nsdelegate`，然后把 `cgroup.controllers` 里的每一项写进 `cgroup.subtree_control` | `cgroup.controllers` 可读且 `f_type` 是 cgroup2；`boot S5.3: subtree control: +cpu …` 一行至少有一个 `+`（真内核上由 qemu-boot 断言） |
| S5.4 scope | 不是 PID 1，或 `/sys/fs/cgroup` 不是 cgroup2（容器里照试） | 建 `helmsman.scope` 并把 PID 1 写进它的 `cgroup.procs`；任何一步失败只记一行 INFO 并继续 | 自己的 pid 在该目录的 `cgroup.procs` 里（失败只 WARN，不影响启动） |
| S5.5 fstab | 有既非 `/` 也非 `noauto`/`swap` 的条目（容器里 SKIP） | 按挂载点深度排序后逐条 `mount(2)`：`noauto` 不碰、`_netdev`/网络类型延后、`nofail` 记 WARN、其余失败即阶段失败 | 见 §11.1.2（`is_mount_point` + 逐条结果） |
| S6 machine-id | `/etc/machine-id` 与 `/run/machine-id` 都不是有效 id | 生成 32 位小写十六进制写 `/run/machine-id`(0444)，再试 `/etc/machine-id` | 长度与字符集 |
| S7 seed | `/var/lib/helmsman/random-seed` 存在且恰好 512 字节（否则 SKIP）；容器里整段 SKIP | 读这 512 字节写进 `/dev/urandom` | 无（写进内核熵池的东西读不回来，不假装能验） |
| S8 hostname | `/etc/hostname` 有非空且 ≤64 字节的名字 | `sethostname` | `gethostname` 读回比较 |
| S9 services | — | 不设阶段：`main.c` 在 `hs_boot_run()` 之后才读单元目录，顺序天然成立 | manager 报完成/失败 |

S7 两半必须成对：只在关机写、开机没人读的文件是死的；只在开机读、没人写的文件是空的。所以 `boot/seed.c` 里同时有阶段 S7 和 `hs_boot_seed_save()`，后者由 §11.4 的关机序列调用。

**S7 在容器里跳过**：被搅的熵池是宿主内核的，把宿主自己的 512 字节再拌回去是个空操作；而那个文件会落在运行时拥有的 `/var` 上——镜像层或别人的 bind mount。不是我们的熵，也不该写在我们不拥有的地方。systemd 在容器里同样跳过它的 random seed。

**S5.3 的第二件事：`cgroup.subtree_control`。** cgroup2 的控制器不是全局开关：一个子 cgroup 能不能用 `cpu`/`memory`/`pids`，取决于**父**有没有把 `+cpu` 之类写进 `cgroup.subtree_control`。不写这一步，S5.4 的 `helmsman.scope` 里只有 `cgroup.*` 文件——`cgroup.events` 的 `populated` 照常能读（`KillMode=control-group` 靠的就是它），但 `pids.max`、`cpu.max` 一个都不存在，任何以为"scope 里有资源控制"的下游都会在运行时才发现文件不见了。

- **名单从 `cgroup.controllers` 读，不硬编码**：没有 `CONFIG_IO_CGROUP` 的内核没有 `io`，写 `+io` 是对一个不存在的文件写，错在 errno 上而不是在"这台机器不支持"上。chimera 的 `cgroups.sh` 就是当年假定 `+cpu` 一定存在才学到这一条——读一个文件去写另一个文件，顺序就是诀窍。
- **整批写失败就逐个重试**：`cpuset` 在 root 上还没分 cpus 时会拒，一个不听话的控制器不该让其余的一起失败。`boot S5.3: subtree control: …` 那行报的是**实际生效**的那些，不是我们请求的那些；一个都不生效时报 `none`。
- **两步都不碰内核，所以都有单测**：`src/boot/cgroup-delegate.c` 只做「`cgroup.controllers` 的文本 → 要写的行」与「整批被拒后逐个留下能用的」，写文件是调用方传进来的回调（`hs_cg_write_fn`）。这段原本只有 QEMU 一条腿，而 QEMU 只走成功路径——整批被拒、逐个重试、一行都放不下这些分支没人跑过。抽出来之后 `tests/unit/test-cgroup-delegate.c` 跑全部分支，也是它抓到两个真 bug：逐个重试时把「从这个 token 到行尾」当成一个名字去写（于是每次都在重复请求后面所有控制器），以及最后一个 token 之后指针越过结尾多读一个字节。
- **必须在 S5.4 搬东西之前做**：root 是唯一"既有进程、又能有子树"的 cgroup（`no internal process` 规则不适用于它），一旦把 PID 1 写进 scope，root 上再启用控制器就是另一件事了。
- 容器里这一阶段照旧 SKIP（宿主的 cgroup2 且通常只读）；真机上由 `tools/qemu-boot.sh` 断言那一行至少有一个 `+`。

**S5.4 只做一件事：让"这次开机启动了哪些进程"变成内核的回答。** `helmsman.scope` 是一个 cgroup2 子目录，PID 1 自己走进去，之后派生的每个进程自动继承——不逐个搬孩子，也就没有"搬之前它已经 fork 了"的窗口。它的三个用途各不相同，缺一个仍能关机：

- `cgroup.procs`：本次开机启动的进程清单；
- `cgroup.kill`（内核 5.14+）：一次写 `1` 结束整棵子树——只当最后手段用，理由在 §11.5：能点名的进程不该被整刀切；
- `cgroup.events` 的 `populated 0`：内核说这棵子树空了，比逐个 pid 猜"还在不在"强。

**它不是 `/proc` 的补充，它是边界。** 关机时结束谁，取决于"谁是我们这一轮的"：子树里的进程，结束；子树外的进程——容器运行时把它挪出去的那些——是别人的，不碰。运行时把进程移出我们的 cgroup 正是为了让"结束这次开机"不等于"结束它们"，再用 `/proc` 把它们捞回来，等于把这个决定推翻。所以清点只读 `cgroup.procs`（§11.5）。

**先于 scope 存在的进程，在 S5.4 被收养。** initramfs 的帮手、`/init` 在 exec 成我们之前 fork 的孩子，都继承的是 root cgroup，scope 列不出它们。它们确实是我们这一轮的（那时机器上还没有别人），所以 `hs_scope_create()` 之后立刻把它们写进 `cgroup.procs`。**收的是整棵后代树，不是直接孩子**：把父进程写进 cgroup 不会带走它已经存在的孩子——内核只保证此后的 fork 继承——所以过滤器是"以 PID 1 为祖先"，靠反复扫表收敛，而不是 `ppid == 1` 的一跳。这一步之后，"子树"就是"这台机器上归我们管的全部"。

**收养是循环，不是一遍。** 一遍之后还要再读一次表：孩子在父进程被写进 scope 的那一瞬间之前 fork，就落在我们取过的任何一张快照之外，而迁移父进程不会带走它，于是它在边界外待满整整一轮。所以 `hs_leftover_adopt_wave()` 反复做"读表 → 问 scope 已经持有什么（`hs_scope_pids`）→ 只搬缺的那些"，一轮没搬动任何人就停；上界 16 轮只是为了让"循环"不是"死循环"，安静的启动是两轮（一轮找到、一轮确认没有新的）。搬不动的必须记账而不是跳过：`ESRCH` 是它自己走了（`gone`），其余基本是 `EPERM`（`failed`），S5.4 打一行 WARN。**不能把这两种混成一种**——权限错误意味着它还在边界外跑，而关机时它会落到 `count_outside()` 里被算成"别人的进程"，那正好是错的：它是我们这一轮启动的，只是我们没搬动它。

**没有任何一条是开机的要求。** 容器运行时不委派 cgroup 时 `mkdir` 返回 `EROFS`；老内核没有 `cgroup.kill`；`/sys/fs/cgroup` 可能根本不存在。三种情况都只落到一行日志，然后 `/proc` 那条老阶梯照常工作。这是"能知道得更多"的改进，不是新依赖。

`/dev/shm` 与 `/sys/fs/cgroup` 是相对最小 init 的两处增补：没有前者 `shm_open` 全废，没有后者 cgroup 归位没有落点。

挂载一律用 `mount(2)`，不用 `fsopen`/`fsmount` 新 API（需要内核 5.2+、代码翻倍、错误语义不统一）。要换只换 `boot/sys.c`。

### 11.3 失败与恢复

```
阶段 FATAL
  → /run/helmsman/boot-failure.log（阶段 id、errno、一行原因）
  → console 输出一行（形状对齐 dinit 的加载失败文案）
  → 早期启动到此为止，管理器照常起来（degraded），不重跑这个阶段
  → --auto-recovery ? 启动 recovery 服务 : 显示 console 菜单并等待
  → 绝不 exit，绝不循环重启
```

**recovery 不是一种模式**，是"同一个启动动作换了目标"：

- 一个名字叫 `recovery` 的普通服务，可以有依赖、重启策略、日志
- 四个入口一个出口：`--auto-recovery`、console `e` 键、控制面 `start recovery`、`SIGRTMIN+1`
- 防循环三道闸：已在 recovery 中不再进入；recovery 失败只报错不重试；boot 重跑必须有人明确下令
- `recovery` 服务不存在或起不来时：报一行错，回到 console 菜单，**进程不退出**
- console 菜单在事件循环里以 fd watcher 实现，**不得阻塞读**，否则控制面一起失联
- `s` 键走 `boot/exec.c` 直接执行 `/bin/sulogin`（失败退回 `/bin/sh`），**不经过单元加载器**——加载器本身可能就是坏的

**boot 停下来不等于机器不启动**：`hs_boot_run` 返回失败后记一条 ERR（含 errno 与 `strerror`），再记一条"boot stopped at S5.1; starting the services anyway"，然后照常进管理器。没有 `/proc` 的机器是坏的，什么都不启动的机器更坏；`status` 会把这件事算成 `degraded`。

`status` 的 `maintenance` / `degraded` / `running` 是**算出来的**，不是存下来的。

口径是**当前故障**，不是发生过的故障：一个单元失败后又被 `start` 成功拉起，`status` 回到 `running`——现在确实在跑，报 `degraded` 才是说谎。历史失败要留就得另存（事件记录或故障账本），不能掺进同一个状态字段，否则"现在坏了"和"曾经坏过"开始互相污染。`maintenance` 优先于 `degraded`：一个连 `/proc` 都没有的机器是在修，不是在带着故障跑。

### 11.4 关机的挂载处理

镜像 §11.2 的另一半，只在**裸机 PID 1**（`hs_virt_is_bare_metal_manager()`）上跑；容器里和开发运行一律跳过——卸宿主的挂载不是"关机"，是破坏我们作客的机器。

顺序：**结束残留进程 → 写回种子 → `sync()` → 逆序卸载 → `sync()` → `/` 重挂只读 → `sync()`**。

- **先结束残留进程**，因为它们才是"卸载时 EBUSY"的主要来源：服务都停了以后还活着的进程，都是单元不认识的——守护化出去的孙子、跟父进程失联的帮手、根本没读单元的那个。它们的顺序是 SIGTERM → 3 秒宽限 → SIGKILL → 再等 2 秒，然后把结果记进报告：`ended N leftover process(es), M needed SIGKILL`，还剩的就 `N survived SIGKILL`（WARN，然后照样往下走）。**绝不无限等**：一台因为一个进程赖着不走而关不掉的机器，比一个没有机会清理的进程更坏。
- **然后是种子**：它要在 `/var` 还挂着、根还可写的时候落地（残留进程已清，写种子时没人能再来改它）。
- 三个 `sync` 一个在卸载前（让服务的写入先落盘），一个在重挂只读前，一个在最后。

**运行时的耐心就是容器关机的预算。** 容器里上面这一整段不跑，所以容器关机的时长只有停止相位：`hs_supervisor_shutdown()` 一轮把全部单元同时置 `STOPPING`，各自按 `TimeoutStopSec=`（默认 10 秒）计时，不是串行排队等——所以最坏是"最长的那一个"，不是"全部加起来"。运行时的窗口比这个数还小：`droidspaces stop` 等 15 秒，docker / podman 默认 10 秒。也就是说容器里的关机预算 ≈ 停止相位，正好落在窗口内；而 systemd 的默认 `TimeoutStopSec=90` 秒在同样的 15 秒窗口下必然被砍，我们默认的 10 秒是"能被运行时等完"的量级，这不是巧合而是选它的理由。单元把 `TimeoutStopSec=` 抬到窗口以上时，运行时会在窗口末尾 `SIGKILL` init：那等价于 `SIGRTMIN+13` 那条强制路径，安全，但日志会断在那一刻，`exiting container` 不会出现。裸机没有这个窗口，唯一的约束是残留清扫的 3+2 秒和卸载的重试。

- **优雅关机对卡在 `mount(2)` 里的子进程没有期限，靠强制那一路兜底**：优雅路径的长度由单元自己的 `TimeoutStopSec=` 决定，而 `.mount`/`.swap` 没有 `[Service]` 段，也就没有这个键（在 `.mount` 里写它是加载错误，§10.5）。于是"打在一个不回应的服务器上的挂载"会让优雅关机一直等下去——`hs_supervisor_settled()` 把它算作没安静，循环就不退。这是事实而不是遗漏：`SIGINT`、`SIGRTMIN+13`、或再来一次 `poweroff` 都走强制那一路，`hs_supervisor_shutdown_force()` 对它 `SIGKILL`（`SIGTERM` 没有用：mask 被子进程继承了，理由写在 `helper.h`），接着关机照常从 mountinfo 卸挂载。容器里更不会无限：运行时的窗口到点会 `SIGKILL` init，那等价于强制路径。**将来若要"优雅也一定有界"，正解是整笔关机预算**——与下面 scope 释放那条同一个来源——而不是给 `.mount` 新开一个超时键：一个只在关机时有意义的期限，写成单元配置就是在邀请别人以为它在别处也生效。
- **scope 释放的同步等待会在关机路径上累加，这笔延迟该由关机预算管**：每次释放最多等 40×5ms，只在被 SIGKILL 的子树真的还没消失时才花满（§13 的 `wait_empty()`）。请求性 `stop` 付它，是为了不把"60ms 后才空的子树"报成 straggler——那是假话，还赔掉一代目录。关机是另一回事：一百个带子进程的服务依次释放，最坏各自等满，二十秒之后才开始卸载。**解法是"整个关机一笔预算"或"用定时器重试释放"，不是把等待删掉**——删掉就把那句假话搬回来了；也不是"只让关机路径等"，那正好反了。现在没做，因为要真撞上"一批进程赖在 SIGKILL 之下"才痛，而它要改的是释放路径的状态机：出错的形态恰恰是被放弃的那个目录。条件写在这里——真出现关机为此超时的现场，就照这句改。
- **卸载清单来自 `/proc/self/mountinfo`，不是启动记账。** 记账只有在"每个挂过东西的路径都记得写进去"时才正确；mountinfo 按定义就是对的，而且顺序免费：按路径深度降序，子先于父。`/` 不在清单里（它只重挂只读，不卸载）。
- **一条 mountinfo 记录 = 一个挂载实例，不按路径折叠。** 同一个挂载点出现两次就是两层叠着，`umount2` 每次只摘一层；把它折叠成一项，报告里是"卸完了"，机器上还留着下面那层——这是这份清单唯一能错得看不出来的方式。清单因此按记录数动态分配（`realloc` 倍增），深浅顺序照旧：同路径的几层会相邻，最上面那层先摘，正合 `umount2` 的语义。`HS_MOUNT_MAX` 不是表的大小，是**故障阈值**（4096）：超过它的 mountinfo 描述的不再是一台机器而是故障，才回 `-ENOSPC`，且此时不交出半成品清单。
  注意这跟 S5.5 里"fstab 同一挂载点重复时取最后一条"不是一回事：那是配置文件里写重了，一台机器只该挂一次；这里是机器上真实叠了几层，就得摘几层。
- **report 先写，再判断有没有活干。** 空清单是一个结果（"没有要卸的"），不是"没有报告"：`hs_shutdown_unmount()` 在入口就把 `unmounted/failed/retried/left` 写进调用者的结构，调用者不会读到栈上的旧内容。
- **挂载点没有长度上限。** 以前超过 `HS_MOUNT_PATH_MAX`（256）的记录被当作"看不懂的行"静默跳过——那不是缓冲区越界，却会让一个合法挂载留在机器上而报告看起来完整。现在路径按记录长度动态分配、`hs_strdup()` 进清单；分配失败回 `-ENOMEM`，而不是"没有要卸的"。
- **`/proc` 最后卸。** `/proc/self/mountinfo` 是唯一能看见"还剩什么"的地方，它要是夹在中间被卸掉，剩下的只能报"我们试过几次"，而那个数正好会掩盖活下来的挂载。所以 `/proc` 单独排在队尾：先卸其余全部，再读一次 mountinfo 得到真实剩余数，最后才摘 `/proc`。这也是 `hs_shutdown_report.left` 的来源——读不到就置 `HS_MOUNT_LEFT_UNKNOWN`，绝不写成 0。
- **mountinfo 里的挂载点带八进制转义**（`\040` 空格），必须解码后再交给 `umount2`，否则带着字面 `\040` 的路径卸不掉也删不掉。
- **`EINVAL` / `ENOENT` 算成功**：已经没了就是我们要的结果，"本来就没有"同理。
- **失败一次就够，第二次是懒的**：第一遍只用普通 `umount2`；只有失败的那些做一次 `MNT_DETACH`。机器上总会有"看不见的进程还开着它"的挂载（本进程自己就开着 `/dev`），懒卸载让内核在最后一个引用消失时收尾，而不是让关机卡在 EBUSY 上。
- **懒卸载也失败只记 WARN，不阻止退出**：拒绝下电比留下一个挂载更坏。
- **上面任何一步失败都是警告，不是关机失败**：没有种子是熵少一点，`/` 没改回只读是脏一点，机器还是要停的。
- **卸载失败也照样把 `/` 改回只读。** 只读的根比空的挂载表更值钱：卸载中途停下的机器，`remount,ro` 是停机与脏文件系统之间最后一道东西，把它挂在"卸载全部成功"的条件后面，等于让根在整个 halt 期间保持可写。
- **信号发到进程上，不是发到一个数字上**：`kill(pid, sig)` 的名字是 pid，而 pid 是内核会复用的数字——在"读表"和"发信号"之间那个进程退出、号码被下一个进程拿走，这一刀就砍在陌生人身上。所以先 `pidfd_open(pid)` 拿到进程句柄，再用 `pidfd_send_signal(fd, sig)`：句柄绑定的是进程而不是号码，目标在 open 之前已经死了就是 `ESRCH`，绝不会落到别人头上。没有 `pidfd_open` 的内核（5.3 以前，`ENOSYS`）只能退回 `kill(2)`，那是旧的窗口，也是唯一能给的答案。glibc 2.36 才有 wrapper、musl 一直没有，所以这里用 `syscall(SYS_pidfd_open, …)` 的裸调用。
- **发不出去的信号不等于走了**：信号失败只有 `ESRCH` 说明目标不存在。`EPERM` 说明它还在，只是不归我们管——把它当成"已经走了"会让升级逻辑跳过它、让 `survived` 少算一个，而这一遍清理的全部意义就是"关机时还有谁活着"这句话是真的。所以除了 `ESRCH` 之外的失败都保留在集合里：SIGKILL 阶段再试一次，报告里单独记 `refused`，日志说"`N` could not be signalled, `M` still running"，而不是说结束了。
- **读不完的目录是错误，不是短清单**："这些就是全部进程"和"这些是我读到一半的进程"不是同一个答案，调用方要据此决定能不能往下走。`readdir()` 的 `EOF` 与出错靠每轮前置 `errno = 0` 区分，出错就整趟返回 `-errno`，`/proc` 打不开同理。
- **为什么把真实层拆开暴露**：`hs_leftover_list_rest()`、`hs_leftover_list_dir()`、`hs_leftover_alive_rest()`、`hs_leftover_wait_ms()` 单独导出，因为它们都不发信号，在开发机上跑一次不会有后果，可以逐条钉住（列表里有刚 fork 的孩子、没有自己和 pid 1；活/僵尸/已收割三种判定；等待真的等够）。`list_dir()` 多一个目录参数，是为了把过滤器放到一个由测试摆布的目录上：活着的子进程被收进来，`1`、自己、非数字名、带尾巴的数字、不存在的 pid 全被挡在外面，顺带钉住"路径不存在是 `-ENOENT`、给了个普通文件是 `-ENOTDIR`"。整趟 `hs_leftover_end_rest()` 只在 pid 1 上调用：它的正确行为就是把开发机上的编译器、测试 harness 和兄弟进程一起结束掉，这件事只该在客机里发生一次，由 QEMU 的断言来钉。
- **结束残留进程的边界**：只按 `/proc` 里"现在活着、不是 1、不是自己、不是内核线程（`/proc/<pid>/exe` 读不到）、不是僵尸（`stat` 的 state 是 `Z`）"这一组条件挑；不查进程树、不看 cgroup、不关心它是谁的孙子。pid 复用在这一步之后没有意义，因为接下来没有任何东西还需要它活着。
- ~~**不做的事**：不写 cgroup 级 kill~~（上面这遍已经覆盖了同一批进程，而 cgroup 版本需要 cgroup2 且容器里根本没跑过）——**这条理由是错的**，见 §11.5：一遍平铺的 `/proc` 清单漏掉清点之后才 fork 出来的进程，而 cgroup 恰好能补这一刀；cgroup 不可用时降级回老路径。**`reboot(2)` 曾经也在这条清单里**，理由写的是"下电是策略，不是管理器的默认行为"——那条理由是错的，见 §11.5：不是默认动作的问题，而是 PID 1 没有别的选择。
- **真机上的已知现象**：`/dev` 每次都会 EBUSY（本进程持有它），由懒卸载兜住并记一行；`test-shutdown` 钉住"只有那一个走懒路径"，QEMU 作业钉住"它也真的被卸掉了"。
- **真机上的验证**：容器里没有 `unshare(1)`，叠加挂载造不出来，所以由 QEMU 客机的 `/init` 在 exec 之前造——`/mnt/stack` 上叠三层 tmpfs，另加 80 个各自挂一层的路径，一共 91 个非根挂载实例，超过旧上限 64。断言是 `0 mounted left, 91 unmounted`：既钉住"同路径三层都摘掉了"，也钉住"没有在第 65 个停手"。

### 11.5 最后一下：PID 1 的收尾是系统调用，不是 return

§11.4 那一串跑完之后，`main()` 以前是 `return`。对普通程序那是结束，对 PID 1 是**内核 panic**："Attempted to kill init"，而且发生在挂载已经只读、日志已经没地方可写之后——最需要说清楚的一句话，恰好在最说不出来的时候。

所以关机序列的最后一件事是 `sync()` 再 `reboot(2)`，和 systemd-shutdown 的收尾同一个动作：

| 请求 | syscall | 容器里 |
|---|---|---|
| `poweroff` | `RB_POWER_OFF` | `EPERM` → 记 `exiting container`，正常返回，退出码 0 |
| `reboot` | `RB_AUTOBOOT` | 同上 |
| `halt` | `RB_HALT_SYSTEM` | 同上 |
| 没人指定（`shutdown` 动词、SIGTERM） | `RB_POWER_OFF` | 同上 |

- **默认是下电**，不是"停下来不管"：systemd 的 `exit` 动词在裸机上也是 fallthrough 到 `RB_POWER_OFF`。一台已经停完服务、卸完挂载、根只读的机器，唯一还有意义的状态就是关掉。
- **容器里不试 `reboot(2)` 到底**：`EPERM` 是预期答案（多数运行时剥掉 `CAP_SYS_BOOT`），重试三次就停手，然后按 §12.2.1 退化为 exit。容器里也不做最后那次 `sync()`：写入属于宿主内核，宿主会同步，而本进程要退出而不是停一块盘。
- **`EPERM` 重试，其它错误不重试**：`EPERM` 有可能变（能力晚到、模块晚加载），`ENODEV` 之类的再试一次也是同一个答案。
- **裸机上彻底失败就冻结，不 return**：`freeze()` 之前先打一行 ERR 说明原因。一个停在那儿、日志已经写清楚的 init，好过一台 panic 且说不清为什么的机器。
- **测试怎么敢跑它**：`hs_final_run()` 的三个动作全是函数指针（sync / reboot / freeze），单测注入即可；真实版本 `hs_final_run_rest()` 只在 PID 1 上调用。QEMU 客机是唯一真跑它的地方，断言落在内核那一行 `reboot: Power down`——那是关于机器的事实，不是我们自己的日志。

**信号入口**（§8 第 4 条的实现）：

| 信号 | 含义 | 动作 |
|---|---|---|
| `SIGINT` | 内核在 ctrl-alt-del 时发来 | `reboot` |
| `SIGTERM` | 运维/父进程的"停" | 关机，用默认动作（下电） |
| `SIGRTMIN+3/4/5` | halt / poweroff / reboot | 正常停机后执行 |
| `SIGRTMIN+13/14/15` | 同样三件事，"立刻" | 跳过 `RunStop=` 与 `SIGTERM`，直接 SIGKILL 再停机 |

- **`SIGTERM` 是偏离 systemd 的一处**：systemd 在 PID 1 上把 `SIGTERM` 当 reexec（sysvinit 兼容）。我们做不了 reexec——服务是我们的子进程，state 在内存里，exec 之后整棵树的账就没了，等于把所有服务变成孤儿。所以 `SIGTERM` 走关机，并把这条偏离写在这里，而不是假装对齐。
- **"立刻"的意思是强制**，而强制有五行，顺序不能换：
  1. **先拆重启定时器**（`disarm_restart`）。这不是整洁问题：`hs_supervisor_idle()` 把挂着的定时器算作"还没完"，循环就继续跑；定时器到期后删掉自己、发现正在关机、直接 return，而它返回的那条路径不会重新检查退出条件——于是所有进程都已死、管理器永远不退出。评审在这一条上是对的。
  2. 清掉 `start_pending` 与 `waiting_deps`：一个排队的启动不会再被尝试，留着这个标志会让 `hs_supervisor_settled()` 永远为假。
  3. 把 `STARTING` 和 `STARTED` 都推进 `STOPPING`。只处理 `STARTED` 会在启动中途强制时把服务记成 `exited-nonzero`/`terminated-by-signal`——正在主动关机的机器不该报告一个失败单元。
  4. 对主进程和正在跑的 `RunStop=` 各发 `SIGKILL`；`kill` 的 `ESRCH` 之外都记一行 WARN。
  5. 状态是 `STOPPING` 但根本没有进程的（依赖没满足就排着队的、internal 单元），直接补 `HS_EV_STOPPED`：不会有 reap 来替它说这句话。
  服务还是子进程，还是要被 reap，所以循环照常跑到最后一个子进程消失。
- **读不到子树时收窄，不扩大**：scope 存在但 `cgroup.procs` 读失败（权限、目录坏了）与"根本没有 scope"是两件事。后者只能退回 `/proc`；前者若退回 `/proc`，一次权限问题就变成了全机器清扫——边界会以最不该的方式失败。所以读不出来就**一个都不结束**、返回错误让调用方记一行，关机继续往下走。这不是把问题往后丢：容器运行时在容器退出时有自己的兜底（整棵 cgroup 或整个 PID namespace 一刀），我们不接管它的边界，进程也没有因此变成没人管的——最坏的后果是多占一会儿挂载，由 §11.4 的懒卸载接住。若在这里用 `/proc` 补刀，杀到的可能正是运行时还没轮到收拾的、不属于这次关机的进程，那个代价没有"多挂一会儿"可以偿还。同理，PID 1 无法离开 subtree 时不再改用 `/proc`：逐 pid 清扫照跑（`hs_scope_pids` 本来就剔掉自己），只是 `cgroup.kill` 这一刀禁用——它在子树里会把自己也结束掉——收手判据从内核的 `populated 0` 换成"子树里只剩我自己"。
- **没有 scope 时，认领靠 PID namespace**：`/proc` 在共享宿主 PID namespace 的容器里、或宿主 `/proc` 被 bind 进去时，列出的不是我们的进程。所以降级路径要证明所有权：`/proc/<pid>/ns/pid` 与 `/proc/self/ns/pid` 是同一个 inode 才算我们的，证明不了一律不要。没有 `/proc/self/ns` 说明内核没有 PID namespace，那份清单就是唯一的机器；读它出错则视为证明不了，一个都不结束。
- **清点只读子树，边界外的只是记账**：有 scope 时清单来自 `cgroup.procs`，不读 `/proc` 当杀名单——`/proc` 回答的是"这台机器上所有活着的进程"，而机器上不是所有东西都归我们管。被运行时挪到别的 cgroup 的容器进程、别人起的东西，`kill` 得到也不该杀：写在 `outside` 里，日志说一句 `N process(es) outside the scope, left alone`，然后照样下电。没有 scope（容器没委派、老内核、没有 cgroup2）时才退回 `/proc`，那也是唯一的一张表，报告里 `by_cgroup` 为假、日志说 `no cgroup scope, the list came from /proc`。
- **清点之后出现的一个个结束，不是一刀切**：宽限期过了以后，序列**重读同一张表**——有 scope 就是 `cgroup.procs`，它已经是当前的，孩子一 fork 就在里面；没有 scope 就是 `/proc`。没见过的进程当作新来者处理：先 `SIGTERM`，下一轮还不走再 `SIGKILL`，每个都按 pid 记账（报告里的 `swept`）。这是"父进程收到 `SIGTERM` 后 fork 一个孩子再退出"的最小暴力解法：一刀切会结束没人点过名的进程，而这一个至少有一个 pid、一行日志。
- **`cgroup.kill` 降级为最后手段**：只有当逐进程的那几轮**跑完了预算、子树仍然非空**才写 `1`（报告里 `cg_killed`）。一夜之间把整棵子树无声地杀掉是错的：它结束的是没人点过名的进程，日志里"子树"不是一个可以被核对的说法；而 fork 风暴是逐进程唯一跑不过的东西，那种情况下拒绝下电是更坏的失败，所以这一刀留着。写之前先把 PID 1 挪到父 cgroup——子树里有我们自己，把自己杀掉就没有后面的卸载了（父 cgroup 是 root，root 不受"无内部进程"规则约束，所以这一步合法）。没有 `cgroup.kill`（内核 <5.14）时这一刀跳过，逐进程那几轮照跑。
![关机侧的清扫：清点、宽限、逐轮重读，整刀切只留作最后手段](images/shutdown-sweep.png)

*图（§11.4 的第一段）：实线是流程，虚线框是这么做的理由。两条出边值得注意——左边那条是"还有预算就再来一轮"，下边那条才是 `cgroup.kill`。*

- **结束时信内核的计数**：`cgroup.events` 的 `populated 0` 一旦成立，`survived` 就归零——逐 pid 轮询"还能杀到吗"只是个近似，僵尸和刚死未回收的进程都会骗过它。回收死孩子（`waitpid(-1, WNOHANG)`）要在看 `populated` 之前做，僵尸也算"有人"。**反过来也成立**：写完之后内核还说"有人"，那是 `survived` 说不出的事实（它只数清点过的进程），于是报告单列 `scope_populated`、日志单独一行，而不是把"我看不见"说成"没有人"。
- **最终动作是第一个说出口的那个**：`hs_final_latch()` 只在 `NONE` 时接受动作，之后再来的不同动词记一行 `already reboot (asked by …), ignoring poweroff` 并丢掉。理由很实际：`Powering off.` 已经写进日志、syscall 即将发出，再接受一个 reboot 就是对一个已经做出的决定撒谎。**紧急程度单独累加**：强制请求照样强制，因为"有个服务不肯走"这个理由不会因为动词已经定了而消失。
- **ctrl-alt-del 的连击限流不做**：systemd 在 2 秒内第 8 次 ctrl-alt-del 时跳到"立刻"动作。我们没有 target 可以跳，两次请求的效果本来就一样。

---

### 11.6 启动写盘：要么整条，要么不留

三处写入（阶段进度、machine-id、随机种子）原先都是"一次 `write()`，短写算失败"。短写不是异常：`write()` 返回少于请求的字节数是正常结果。把它当失败会留下一条写了一半的进度记录，而下次启动读取它时，读到的是一个不存在的阶段 id 或半行垃圾。

- **一个写入循环，三个调用方**：`hs_write_all()` 在 `util/file.c`，重试 `EINTR` 和正数短写，零进展回 `-EIO`（"内核一个字节都没收"是文件的事实，不是耐心问题）。`seed.c` 原来自己有一份 `write_full()`，它的循环在 `n == 0` 时不会前进——正是零进展那个洞；现在只剩一份实现。
- **阶段的追加可回滚**：`progress_append()` 在写之前用 `lseek(fd, 0, SEEK_END)` 记住起点，写失败就 `ftruncate()` 回那个长度。半条记录比没有记录更坏：下次启动会把它读成一个阶段。
- **种子的 `rename()` 之后还要 `fsync()` 父目录**：文件 fsync 保证的是内容，目录项是另一份状态；不刷目录，掉电后可能得到旧种子（或没有种子）而新内容成为孤儿。目录打不开或 fsync 失败按错误返回，不吞。
- **deferred 队列满了要说话**：`hs_boot_run()` 的两遍走法用固定 8 项记录"还不能跑"的阶段，超过容量原先直接跳过（既没进队列也没日志）。现在打一条 WARN：这个阶段不会被重试，也不会被记成完成，下次启动再来。阶段表远小于 8，所以它是断言而不是路径。
- **收养扫不满 16 轮也要说**：`hs_leftover_adopt_wave()` 每轮只搬新出现的进程，搬不到就收敛。16 轮用尽仍有新进程（fork 快过读取）时，`hs_adopt_report.converged = false` 并打 WARN——"边界就是这些"这句话在没有收敛时是假的。

## 12. 容器与裸机

### 12.1 判定链（顺序不可调）

| 顺序 | 探测点 | 结论 |
|---|---|---|
| 1 | `/run/host/container-manager` | 按名字翻译 |
| 2 | 自己是 PID 1 时读 `$container` | **空值 = 明确不是容器**（权威），未设置 = 继续 |
| 3 | `/run/helmsman/container` | 按名字 |
| 4 | `/proc/1/environ` 里的 `container=` | 按名字（需 CAP_SYS_PTRACE，失败忽略；逐字节流式扫，见下） |
| 5 | `/run/.containerenv` → Podman；`/.dockerenv` → Docker | 必须放在最后，否则误判 |
| 6 | `/proc/self/ns/pid` 的 inode ≠ `0xEFFFFFFC`（`PROC_PID_INIT_INO`） | container-other |
| 7 | 都不匹配 | 裸机 |

**第 6 步只能比"我自己的 inode 与内核的初始 inode"，不能比"/proc/self 与 /proc/1"。** 那两个更自然的写法在两个正好最要紧的场合失效，而且失效方向都是"把容器当裸机"：

- **我们自己就是 PID 1**（容器里的 init 就是这种形状）时，`/proc/1/ns/pid` 就是 `/proc/self/ns/pid`，比较一个东西和它自己，永远答"一样"。于是不设标记的运行时被判成裸机，关机相位会去卸它宿主的挂载——§12.2 里那条"卸宿主的挂载不是关机，是破坏"正是这种情形，不是假想的。
- **`/proc/1/ns/pid` 读不到**：hidepid、或 `/proc` 来自另一个命名空间，`stat` 直接 EACCES；而 `/proc/self/ns/pid` 按定义一定可读。

`0xEFFFFFFC` 是内核 `include/linux/proc_ns.h` 的 `PROC_PID_INIT_INO`，初始 pid namespace 的 inode 从这个固定值开始分配，所以这个数跨版本稳定——它是这里唯一值得写下来的魔数，别的命名空间拿到的是后面顺延的值。`hs_virt_probe.pidns_init_ino` 允许传一个替代值，测试用自己造得出的 inode 充当"初始"。这条是实测定的，不是推理：Android 上 Droidspaces 里跑的 systemd 262 打的是 `Detected virtualization container-other.`，而它既没有 `/run/host/container-manager`、也没有 `$container`——唯一能答出这一句的就是第 6 步。

**第 4 步也不能定长读。** `/proc/1/environ` 是一串 NUL 分隔、没有声明长度的条目：读进 4 KiB 缓冲再扫，"变量排在 4 KiB 之后"就变成"没有证据"，而第 4 步没有证据时会继续往下走、最后可能答裸机——和上面两个写法错在同一个方向上。改成逐字节流式扫（systemd 的 `getenv_for_pid()` 同理），键名和值跨任何块边界都不受影响；值超过 63 字节按无证据处理，因为半截名字比没有答案更坏。

**不检测 VM，是有意的。** 只答 container 那一半：kvm/qemu/vmware/xen/hyperv/wsl 需要 DMI、CPUID、`/proc/cpuinfo` 的 hypervisor 位一整套，而 helmsman 在 VM 里和在物理机上做的事完全一样，加进来只会得到一段永远返回同一个结果、没有调用方的代码。哪天某个行为真要按 VM 分叉，再加，并且那时才决定用哪条判据。

**只调用一次**：`hs_virt_detect()` 的唯一调用点是 `src/main/main.c` 的启动序列，结果放进局部变量（`bare_metal` / `in_container`）传下去。没有缓存层，因为还没有第二个调用方；加一层缓存只会让"结果什么时候变"成为一个新问题。

### 12.2 容器里的差异

统一规则：**检测到容器就跳过所有只对宿主机有意义的事**。

- 已挂载的文件系统变成 no-op（S1–S5.3 的 precheck 自然成立）
- 跳过 root 重挂载、root fsck、hostname 设置
- **跳过 S7 的种子**（`skip_in_container`）：熵池是宿主的，把宿主的字节拌回去是空操作；种子文件会落在运行时拥有的 `/var` 上
- 关机时的一整串（结束残留进程、卸挂载、根回只读）都不跑：我们是在别人的机器里作客，收尾就是 `_exit()`
- 不写 utmp（无真 tty）
- 接受容器管理器传入的 `$LISTEN_FDS`，实现容器级 socket 激活

### 12.2.1 关机与重启：容器里收敛成 exit

**关机目标是三种，不是一个**：

| 目标 | 裸机 | 容器（有 `CAP_SYS_BOOT`） | 容器（`EPERM`） |
|---|---|---|---|
| `poweroff` | `reboot(RB_POWER_OFF)` | 结束命名空间，运行时销毁容器 | 退化为 exit |
| `reboot` | `reboot(RB_AUTOBOOT)` | 结束命名空间，运行时重启容器 | 退化为 exit |
| `halt` | `reboot(RB_HALT_SYSTEM)` | 结束命名空间，运行时停容器 | 退化为 exit |

容器里**照样调用 `reboot(2)`，然后接受它失败**。这看着别扭，但不试就不知道：多数运行时剥掉了 `CAP_SYS_BOOT`，于是 `EPERM` 是预期答案，按 `exit` 收尾；真给了能力的运行时里，PID namespace 的 `init` 调 `reboot` 结束的是这个命名空间，正是容器该有的语义。systemd-shutdown 也是这么做的（`(void) reboot(cmd); if (ERRNO_IS_PRIVILEGE(errno) && in_container) return 0;`），凭空跳过这一步只会让我们少一条"到底是没能力还是没走到"的证据。

这不是推演，有实测：droidspaces v7.2.0 在 Android 14 / aarch64 上跑 systemd 262 的 Arch 容器，`reboot` 打出 `Rebooting.` 之后运行时接一句 `Container archlinux is now Rebooting....`，接着同一个容器重新走了整遍开机到 `login:`——`reboot(2)` 结束的是命名空间，运行时看到 init 退出就把它拉起来。`poweroff` 走同一段的 `Powering off.`，然后回到宿主的 shell，容器被销毁而不是整机下电。所以"容器里 reboot 等于 no-op"是错的，我们的顺序（先试、`EPERM` 才 exit）也与这条实测一致。同一台运行时的 v7.3.0 上，Artix + OpenRC 0.64 的 `reboot` 连服务都不停：一行 `The system will reboot now` 之后直接 `reboot(2)`，dbus、sshd、elogind 一个都没停、挂载一个都没卸，容器照样完整重启回来。两相对照说明的不是 OpenRC 省事，而是**容器的重启只取决于 init 退出，不取决于它退出前做过什么**——所以我们在容器里停服务是为了让写入落盘（这块 rootfs 在 `/data` 上是持久的），不是运行时要求的礼节；跳过 §11.4 的挂载收尾也同样成立。注意能说的只有 `CAP_SYS_BOOT` 这一条：同一份日志里 `bpf-firewall` 往 cgroup 上挂 BPF 程序两次都是 `Operation not permitted`、`autofs4` 模块也找不到，它不是全特权容器。判据是 systemd 打完 `Rebooting.` 后没有跟 `Exiting container.`——那一行只在 `EPERM` 分支和无能力的 `exit` 分支出现。

同一份日志钉住两件我们照抄的事，和一件故意不抄的事：

- **先杀后卸**。第二段是 `Sending SIGTERM to remaining processes...`、`Sending SIGKILL to remaining processes...`，之后才进 unmount 循环。我们的 `hs_leftover_scope_end()` 也在卸载之前，顺序相同；差别只在它是两轮广播，我们是逐 pid 记账、新来者下一轮升级（`swept` 那一行就是它没有的）。
- **容器里 systemd-shutdown 不做文件系统收尾**：`need_umount / need_swapoff / need_loop_detach / need_dm_detach / need_md_detach` 全部被 `!in_container` 关掉，因为那些挂载在 `umount.target` 阶段已由 manager 摘过，剩下的整个命名空间会随 init 退出消失。
- **我们仍然卸**。差异是结构性的：helmsman 没有 mount 单元，`mountinfo` 那一遍是唯一的清单，跳过它等于没有任何人摘 `/storage/emulated/0` 这类运行时塞进来的挂载；而卸载发生在私有挂载命名空间里，只放掉我们自己的引用，动不到宿主。

正确做法与 systemd 一致：**PID 1 正常收尾后 `_exit(exit_code)`**，把结果作为退出码交还给容器运行时。

- 正常关机/重启请求 → 退出码 `0`
- 因故障退出 → 退出码 `1`
- 退出前必须：停完所有服务、往 console 打一行 `shutdown: exiting container`；容器里**不做**关机前那次 `sync()`（写入属于宿主内核）

systemd 在 `crash-handler.c` 里写得很直白：*"If we are running in a container, let's prefer exiting, after all we can propagate an exit code to the container manager"*，并且它有独立的 `MANAGER_EXIT` 目标，容器里走 `exit(retval)`、裸机才 fallthrough 到 `RB_POWER_OFF`。我们照这个分层，但**不引入 objective 这个对象**——用 `enum hs_final_action` 三个值（`POWEROFF` / `REBOOT` / `HALT`）加一个 `in_container` 判断即可，见 §11.5。

另外：`SIGRTMIN+24` = `exit`（只对用户实例有效，PID 1 忽略）。这条与 systemd 对齐，让"退出"也能走信号通道。

### 12.3 PID 1 判定

三个独立判断，不可合并：

- `getpid() == 1` → 自己是 PID 1
- `running_in_chroot()` → `/proc/1/root` 与 `/` 的 inode 不同
- `in_initrd()` → 存在 `/etc/initrd-release`

"裸机系统管理器" = `pid==1 && !in_container`，两个条件分别求值。

---

## 13. cgroup 与 capabilities

**原则：只做授权与归档，不做限制与隔离。**

- `capabilities=`：给子进程加 POSIX file capabilities（`cap_iab_set_proc`）。解析按 libcap 文本语法，逗号是分隔符。可选构建（`-Dcapabilities=enabled`）
- `run-in-cgroup=`：把进程放进指定 cgroup，用于归位与收尸。`cgroup.kill` 支持与否用"文件是否存在"探测，不比内核版本号
- 检测：`/sys/fs/cgroup/cgroup.controllers` 存在 → unified；`/proc/self/cgroup` 列了控制器但对应层级未实际挂载 → 忽略该行（用 `statfs` 判断，不解析 `mountinfo`）
- 探测只在 daemon 启动时做一次并缓存

---

## 14. 日志

**功能对齐 journald，存储不采用 journald 的二进制格式。**

### 14.1 要 journald 的哪些能力

| 能力 | 我们的做法 |
|---|---|
| 结构化字段 | 每条记录带 `PRIORITY` / `UNIT` / `INVOCATION_ID` / `PID` / `UID` / `SYSLOG_IDENTIFIER` / `MESSAGE` |
| 双时间戳 | 真实时间（给人看）与单调时间（算间隔，不受改时钟影响）都记 |
| 限流 | `LogRateLimitIntervalSec=` / `LogRateLimitBurst=`（自有键）；超限记一条"已丢弃 N 条"，**不是静默丢** |
| 按服务分流 | 每个服务的输出落到 `StandardOutput=` 指定位置；`StandardOutput=pipe` 时进管理器的有界环，`helmsmanctl catlog <svc>` 回读 |
| 级别过滤 | 记录级别与 console 级别分开设，console 默认 `WARN` |
| 转发 | 可选转发到 `/dev/log`（RFC3164 文本），让 syslog 生态能收 |
| 标签关联 | `$JOURNAL_STREAM` / `$INVOCATION_ID` 让服务自己的输出与被管理的记录能对上 |

限流对 PID 1 是必需品，不是可选项：一个 `restart=always` 的服务每 100ms 崩一次，没有限流就会在几分钟内写满磁盘，把系统拖死。

### 14.2 格式

文件里一行一条，人类优先、可 grep：

```
2026-12-10T17:43:02.123456+08:00 [  6] foo.service[1234]: started
2026-12-10T17:43:02.198001+08:00 [  3] foo.service[1234]: exited status 1
```

**结构化字段不进日志文件，走控制协议。** 订阅事件（`subscribe`）拿到的是完整字段集合；`catlog` 只回原始字节，不解析、不改写——服务写的什么样，拿到的就是什么样。

这是放弃二进制格式后唯一诚实的做法：文本文件没法按任意字段建索引，硬把字段塞进行里只会让 grep 变难、解析变脆。**给人看的写文件，给工具拿的走 IPC**——两边各自干净。

代价要认：没有 `journalctl -u foo --since 1h` 那种索引查询，只能 `grep` + 按时间戳过滤。换来的是 `tail -f`、`grep`、`awk`、`logrotate` 全部直接可用，以及日志文件在系统崩了之后还能被别的机器读懂。

### 14.3 分流规则

- **console 状态行**（`[  OK  ] svc`）与主日志句子（`service svc started.`）是两条不同的输出路径，不可混用；同一事件在主日志里只能出现一次
- 状态行不带 `helmsman: ` 前缀（该前缀只用于主日志）
- 日志输出格式**是对外接口**：一旦有人 grep 它，就冻结了。格式版本写进控制协议，新增字段只能追加
- 默认不捕获服务输出（`StandardOutput=none`）；写了 `StandardOutput=file:` / `append:` 才落文件，默认权限 0600
- 服务的**输入**默认接 `/dev/null`（`StandardInput=null`，与 systemd 同）。这是有意的默认值，不是缺席：继承管理器的 fd 0 意味着服务会读走串口控制台的下一行命令行，或控制客户端的管道。单位里要读某个文件就写 `StandardInput=file:/path`，要旧行为写 `inherit`（自有值，systemd 无此拼法——没有单元应该需要它）。`file:` 打不开**让启动失败**，与 `StandardOutput=` 的"打不开就继续用继承的 fd"相反：输出还有地方可去，输入退回去读的就是管理器自己的描述符。`tty` 归 `RunAsConsole=`，`data` / `socket` 是管理器不做的通道交接，都不在解析器里。`Accept=yes` 的实例永远拿到连接当 fd 0，所以模板里的 `StandardInput=file:` 在加载期给一条 WARN 而不是 ERROR：手动起的实例仍然读那个文件，用一条 ERROR 把「一半情况下正确」的单元整份拒掉不是诚实的报错
- 捕获缓冲区是**有界且允许丢**的：每个服务 32 KiB 环形缓冲，写超了的旧字节被丢弃并计数，`catlog` 的收尾摘要里报 `<N> dropped`。一个刷屏的服务最多浪费 32 KiB 内存，不会拖垮 PID 1；丢弃数是次数统计，不是"日志被静默吞了"
- 服务退出时先读完管道再关闭，`catlog` 因此能读到"最后的话"——崩溃现场正是最需要它的时刻
- 轮转：按大小上限 + 保留份数，自己实现，不依赖外部 `logrotate`（早期启动阶段它还不存在）

---

## 15. 语义检查 / 纠错 / 帮助

三件事共用**同一份字段表**与**同一个解析器**，不允许各写一套。

- **`helmsman-check`**：语法 + 语义。依赖不存在、成环、配置自相矛盾（`restart=always` + `oneshot`）、命令路径不可执行、行尾注释误用，一次全报。支持 `--online` 通过控制面用 daemon 的环境做变量替换（离线时明确警告"环境可能不同"）
- **纠错**：默认只建议；`--fix` 才落盘，且改前留备份。能自动修的（键名拼写）直接给替换，不能的给方向（"这里应写绝对路径"）
- **`helmsman explain <key>`**：直接读字段表，输出取值域与含义。写错时也能查"我该写什么"

诊断输出走 stderr，`No problems found.` 之类的结论走 stdout——`1>/dev/null` 和 `2>/dev/null` 的调用方看到的东西必须是它们预期的。

---

## 16. 测试

四层，各管各的：

| 层 | 手段 | 频率 | 抓什么 |
|---|---|---|---|
| 单元 | 纯函数 + 打桩 | 每次提交 | 状态机转移、解析器、转义、字段表一致性 |
| 集成 | `unshare -Urm`，真 syscall | 每次提交 | 早期启动各阶段、挂载 verify、recovery 路径 |
| QEMU | 真内核、真 PID 1、`rdinit=` | 合并前 | 真 `reboot()`、utmp、console 抢占、fd 卫生 |
| 长跑 | 500 次起停、数百次自动重启 | 每日 | fd 增长、RSS 趋势、cgroup 残留 |

**差分优先于断言**：有参考实现时，两个二进制同输入、归一化 pid/时间戳/ANSI 后逐字节 diff。没有参考实现时，把第一次人工确认过的输出冻结成 golden data——价值在于"diff 一直是无聊的"。

**长跑判据是趋势不是单点**：起止各采一次 fd 数与 `VmRSS`，fd 增长 ≤2、RSS 增长 ≤4 MB 视为通过。

每个修过的 bug 都要变成用例，用例名写症状，不写编号。

### 16.1 构建选项（CI 契约）

CI 里出现的选项就是全部选项，不多不少：

| 选项 | 值 | 作用 |
|---|---|---|
| `-Dtests` | `true`/`false` | 编测试目标 |
| `-Dwerror` | `true`/`false` | 诊断一律当错误；CI 恒为 `true` |
| `-Dc23` | `true`/`false` | 有 C23 编译器时用原生特性，否则走兼容宏 |
| `-Dcapabilities` | `auto`/`enabled`/`disabled` | libcap 支持 |
| `-Dstatic_link` | `true`/`false` | musl 目标静态链接 |

不给 `-Dcxx*`、不给 `-Ddocs`：纯 C，没有第二语言可切。

### 16.2 测试与生产代码同级

这条是硬规矩，不是鼓励：

1. **测试代码进同一套检查。** 700 行上限、`-Werror`、sanitizer、静态分析、行数检查全部覆盖 `tests/`，没有"测试代码可以糙一点"的豁免。
2. **每个修过的 bug 都留下一个以症状命名的用例。** 名字写"销毁时读已释放的 next 指针"，不写"#42"。回归测试的价值在于它会一直红到你真的修对。
3. **错误路径与成功路径同等必需。** 每个返回负 errno 的分支都要有用例：`ENOMEM`（走 `hs_alloc` 注入）、`EINVAL`、`EINTR`、`EAGAIN`、短读短写。只测 happy path 的模块视为未完成。
4. **每个解析器自带 fuzz 目标。** 现在有日志字段转义与时间格式化两个；M1 的 unit 文件解析器、M3 的控制协议解析器各自必须带一个，参照 dinit 对控制协议的 fuzz 做法（它用可注入的 fd 层喂数据）。
5. **参考实现可跑时做差分，不可跑时冻结 golden。** dinit 的 igr-tests 用真进程验行为，我们对得上就用同一份输入跑两边 diff。
6. **断言必须能失败。** 一个永远为真的断言是噪声：先让它红一次，再让它绿。

判定标准不是"覆盖率高"，而是**换一个人来改坏一行代码，测试套件必须有人喊**。

### 16.3 CI 分层

`ci.yml` 管"代码对不对"，`distro-ci.yml` 管"在别人的机器上还对不对"。

| 工作流 | 内容 | 目的 |
|---|---|---|
| `ci` / build-test | 2 架构 × GCC13/Clang18 × C18/C23 = 8 组 | 兼容宏两条路径都得真编过 |
| `ci` / hygiene | 700 行上限、C++ 文件为零、glibc 专属 API 黑名单 | 把口头约束变成会红的检查 |
| `ci` / sanitizer | ASan、UBSan、LSan | 内存与未定义行为 |
| `ci` / gcc-analyzer | `-fanalyzer`（只编 `src/`） | 空指针、泄漏、双重释放的静态路径 |
| `ci` / clang-analysis | `scan-build` + `clang-tidy` | 与 GCC 互补的一套检查 |
| `ci` / coverage | gcovr，`src/` 行覆盖率设下限 | 覆盖率只许升不许降 |
| `ci` / fuzz-build | 编 fuzz 目标，然后每目标跑 20 秒 campaign（`tools/fuzz-smoke.sh`），语料跨提交累积、上限四千条 | 提交自己引入的崩溃在提交上就红；深度留给按需工作流 |
| `fuzz`（独立工作流，手动触发） | libFuzzer × ASan，每目标 60–3600 秒可选 | 边界条件下的内存错误与不变量破坏 |
| `distro-ci` | ubuntu、arch（glibc，动态）；alpine（musl，静态，gcc+clang）；chimera（musl，clang only，动态）× 2 架构 | 双 libc 不是口号，是另一台机器上真编过 |

三处是本项目特有的，参考工作流里没有：

- **不许有 TSan**：设计上零线程，线程检查器没有对象可查。加了反而会让人以为"以后也可以开线程"。
- **运行时依赖只许 libc**：构建后 `ldd` 每个二进制，除 libc/ld/vdso 之外出现任何共享库即判失败。这条挡的是"顺手链个 libcap 再链个 libmount"的滑坡。
- **分析器只编产品代码**：`-fanalyzer` 跟不动函数指针回调，会在测试回调里凭空造 fd 泄漏；测试由三个 sanitizer 作业覆盖，分析器不再重复跑测试。
- **fuzz 分两段跑：每次提交一小段，深度仍留给按需**：`fuzz-build` 每目标跑 20 秒（`tools/fuzz-smoke.sh`，同一份脚本本地可跑，CI 调的就是它），输入是种子加一份跨提交累积、上限四千条的语料——所以这一小段是从上一次停下的地方继续，而不是每次从零。
  这条推翻了原先"按提交只跑 200 次"的分工，理由当时写的是"30 秒的收益接近零"。前提错了：200 次是几毫秒，一个在新输入上崩掉的解析器会一路绿到下次手动 fuzz；而实测 20 秒能把 `ini` 的覆盖从 301 推到 324 再到 336（语料 309 → 734），四目标合计 80 秒在整条 CI 里是零头。原先第二个顾虑——"变成人人点忽略的红叉"——由另一件事回答：失败时崩溃输入以 base64 打进日志、并作为 artifact 上传，红叉的含义是"这里有个输入"，不是"再跑一遍看看"。
  深度没有搬过来：`.github/workflows/fuzz.yml` 仍是每目标 60–3600 秒、独立的语料缓存，按需触发。
- **静态链接的证明只放在 alpine**：chimera 装机不带静态 libc 档案（`libc.a`/`libunwind.a` 缺失），硬上 `-static` 是在跟它的打包策略较劲。chimera 证明的是"clang-only + musl 动态"，alpine 证明的是"musl 静态"，两件事分开验。
- **chimera 单列一格**：它没有 gcc，整套构建只有 clang。这一格若绿，说明"Clang-only + musl"这条路独立成立，不是被 gcc 那条路掩护过去的。
- **变异判据只有三种颜色，跳过的测试不是绿色**：`tools/mutation_judge.py` 是全部九套变异唯一的判据。退出码 `0` = 测试仍绿（变异活下来）、`77` = 这台机器问不了（判据没判）、其余 = 红（变异被抓）。把 77 读成"非零即抓"会在没有 mount namespace 的机器上报出满分，把 77 读成"绿"会放过真窟窿——两个方向都真的发生过：`mount-stop-borrows-the-start-reason` 就是被一个悄悄跳过的判据报成 SURVIVED。所以 `n/a` 既不是 caught 也不是 survived，CI 设 `MUTATION_STRICT=1` 后它直接是判据自己的失败。这套判据本身也有自检（`--selftest`，在变异作业第一步跑）：0、77、其余；skip 在 red 前面不能遮住 red（旧脚本遇到第一个 skip 就 return 的 bug）；`n/a` 在严格模式下必须非零。
- **变异脚本拒绝在脏树上开跑**：脚本会写源码、编译、再写回。树在开始前就脏，它分不清哪一处是自己的改动；被中断的上一次运行留下的正是这种状态——下一次运行报"source text is gone"，而每个判据跑的其实是带着上一轮变异的二进制。一次下午踩了两次。另外 SIGTERM/SIGINT/SIGHUP 都装了回收钩子（`finally` 只管异常，`timeout` 送的是信号）。

- **`unshare -Urm` 前置开关**：Ubuntu 24.04 默认禁非特权 user namespace，集成测试在 CI 里会全红。工作流显式放开 `apparmor_restrict_unprivileged_userns` 并先跑一次 `unshare -Urm true` 自检，避免把环境问题误判成代码问题。

### 16.4 框架与接缝：生产代码必须留的口子

测试是被测模块的第一个用户，因此它有权要求生产代码留下接缝，但接缝必须小到不改变设计：

| 接缝 | 位置 | 为什么必须是生产代码的一部分 |
|---|---|---|
| `hs_clock_set_monotonic_hook()` | `clock.h` | 没有它，定时器用例只能真睡；有了它，整个 timer 套件在微秒内跑完，且不会在慢 CI 上抖 |
| `hs_loop_run_once()` | `loop.h` | 一次迭代一个断言对象。`hs_loop_run()` 只是循环调用它，测试与生产走同一条路径 |
| `hs_alloc()` / `hs_alloc_set_override()` | `src/core/alloc.h` | 内部申请一律走这一层。分配失败路径不注入就永远跑不到，而链接期打桩（`--wrap=calloc`）会被 LTO 和"常量尺寸 calloc 折成 malloc+memset"静默绕开——这两种情况都真在 CI 上发生过 |

框架本身的规矩：

- **断言为零的用例算失败**：一个没断言的测试什么也没证明，不能给它 PASS。
- **宏参数只求值一次**：`HS_EQ_*` / `HS_CHECK` 把参数存进临时变量再比较。这条不是洁癖——早期版本重复求值，`HS_EQ_ERR(hs_loop_timer_add(...), 0)` 真的加了两个定时器，计数翻倍、trace 翻倍，看起来像库 bug。
- **失败信息自带现场**：文件、行号、表达式、两个值；字符串比较额外打印两边的原文（转义后）。
- **`HS_SKIP` 显式**：环境缺能力时输出 `SKIP 原因`，不静默通过，也不假装失败。
- **跳过压不过失败**：一个用例先做了 `CHECK`、后来发现环境不够再 `HS_SKIP`，判定仍是失败，并连"它为什么想跳过"一起打出来。原先的顺序是先看 skip 再看失败，于是这个形状被报成 `SKIP`、失败计数被丢掉、进程 exit 0——一行为了可移植性加的跳过，可以抹掉一个真实的断言失败。框架自己的这条由 `tests/unit/test-harness.c` 钉住：它在子进程里跑一个内层 `hs_test_run`，因为判定的输出和计数器都只存在于那个进程里。
- **用例名写症状**：`cancel_sibling_in_detached_batch` 而不是 `test_17`。

`tests/` 与 `src/` 受同一条 700 行约束：行数检查在 Meson 里跑（`line-limit` + `line-limit-tests`），CI 的 hygiene 也把 `tests/` 纳入扫描范围——包括 glibc 黑名单，所以测试里连 `"%m"` 字面量都不能写。

虚拟时钟与真实时钟不混用：凡是依赖时间的用例必须先 `hs_vclock_reset()`，否则在同一进程里前一个用例装过的 hook 会继续生效。

---

## 17. 里程碑

| 阶段 | 内容 | 验收 |
|---|---|---|
| M0 | 骨架：Meson、兼容层、事件循环、日志、空 main | 双 libc 构建零警告；事件循环单测 |
| M1 | 单元加载器 + 字段表 + 单服务起停 | 加载 20 个边界用例全过 ✅ |
| | 已完成：INI 读取、字段表、加载器、诊断、`helmsman-check`、四态状态机（44 格迁移表）、fork/exec 监督、SIGCHLD 收尸、TERM→KILL 升级、重启策略与限流、`--unit` 开发模式 | |
| M2 | 依赖图 + 状态机 + 重启策略 | 顺序/依赖/失败传播用例 ✅ 已完成：`unit/graph.c`（拓扑 + 环）、`service/deps.c`（闸门、停靠唤醒、停止传播）、`Depends-ms` 与 systemd 键名对齐、`--once`、8 个 deps 用例 + 7 个 graph 用例 + `integration/boot.sh` |
| M3 | 控制面 + `helmsmanctl` | 协议版本协商、异步与取消 —— 四块已完成（控制面；`signal`/`setenv`/`unsetenv`/`env` 与管理器环境层；`load`/`unload` 与运行时依赖图重算；`enable`/`disable`/`mask`/`unmask` 与 `/etc` + `/usr/lib` 双目录加载）：协议（握手/命令/应答）、`src/control/{protocol,server}.c`、`tools/ctl.c`、`--control=`、`--unit-dir=`、7 个协议用例 + `test-install` + `fuzz-ctl` + `integration/{control,units-dir,exec-stop}.sh`，`catlog`（`StandardOutput=pipe` + 32 KiB 有界环 + `DATA` 分块）与 `reload`（新增/更新/移除/活动四类计数）已落地，`test-ring` + `test-catlog` + `integration/{reload,catlog}.sh` 覆盖；待办：`subscribe` 与异步应答 |
| M4 | 早期启动 S0–S9 + fstab + recovery | `unshare` 集成用例全过 |
| M5 | socket / timer / mount 单元 | 三类激活用例 |
| M6 | 容器模式 + cgroup + capabilities | 容器判定链、`cgroup.kill` |
| M7 | QEMU 真 PID 1 与长跑 | 关机、utmp、console、fd 趋势 |

---

## 18. 文件预算

| 目录 | 文件 | 预估行数 |
|---|---|---|
| `core/` | `loop.c` | ~760（拆为 `loop.c` + `loop-timer.c` 后各 <400） |
| | `compat.h` / `dynarray.h` / `string.c` / `llist.h` | 各 <200 |
| `boot/` | `stage.c` / `sys.c` / `virt.c` / `mounts.c` / `fsck.c` / `fstab.c` / `ids.c` / `internal.c` | 2265 合计 |
| `mount/` | `fstab.c` / `name.c` / `option.c` / `unit.c` / `probe.c` | 1170 合计 |
| `unit/` | `ini.c` / `fields.c` / `load.c` / `validate.c` | 合计 <1600 |
| `service/` | `record.c` / `state.c` / `proc.c` / `restart.c` | 合计 <1800 |
| `ipc/` | `server.c` / `client.c` / `notify.c` / `listen_fds.c` | 合计 <1200 |
| `daemon/` | `main.c` / `recovery.c` / `console.c` / `shutdown.c` | 合计 <1400 |

单文件上限 700，超了就拆——**拆分在写的时候做，不是写完再拆**。

---

## 19. 与参考实现的关系

本项目的行为规格参考两处：

- **dinit**：状态机语义、依赖调度、控制协议形态、recovery 行为
- **systemd**：单元文件方言、socket/timer 激活模型、环境变量协议、容器与 cgroup 探测方法

工程实现参考两处自有仓库：

- `dinit-c23`：事件循环、C18 兼容层、容器、测试框架（含 QEMU 差分）
- `faro`：早期启动阶段机、fstab 导入、挂载单元

**故意与参考实现不一致的地方**，逐条记在 `docs/deviations.md`：原行为 / 我们的行为 / 原因 / 对应测试名。这类差异在差分测试里显式标注为预期差异，否则每天都会红一片，久了就没人看了。
