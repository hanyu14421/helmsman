# 测试

测试与生产代码同等级：同一套警告、同一个行数上限、同一个 CI 阻塞标准。
不是"跑一下看看"的附加物。

## 层次

| 层 | 位置 | 抓什么 |
|---|---|---|
| 单元 | `tests/unit/` | 纯逻辑与模块：定时器顺序、自删回调、延迟队列、日志转义、时间换算 |
| 故障注入 | `tests/framework/fault.c` | 第 N 次分配失败时，每个模块要么干净回滚要么报告错误，不许半成品状态 |
| 虚拟时钟 | `tests/framework/vclock.c` | 定时器语义不靠 `sleep` 验证，测试不需要等真实时间 |
| 集成 | `tests/integration/` | 真进程、真信号、真退出码 |
| 模糊 | `tests/fuzz/` | 边界输入下的不变量与内存错误 |

## 规矩

1. **修过的每个 bug 都要变成用例，用例名写症状不写编号。**
2. 测试文件同样受 700 行上限约束；超了按职责拆，不按"测试可以长"放行。
3. 测试与产品代码共用 `-Werror` 与同一套 `-W` 开关，测试代码里的未使用变量、
   有符号无符号混用一样会红。
4. 断言必须能独立失败：一个 `CHECK` 失败不阻止后续检查继续跑，最后汇总。
5. 不用 `sleep` 等状态。时间相关的行为走虚拟时钟，或让被测对象主动汇报。
6. 造时序的 `sleep` 只在没有别的办法时用（`cgroup-scope.sh` 要翻一个假 `cgroup.events`，
   没有事件可等），并且与被测预算之间留至少五倍余量：CI 上 100 多个测试并行时，
   子 shell 的唤醒可以晚一个数量级。这条是两次红换来的——`arch/x86_64` 与
   `ubuntu/aarch64` 各红一次，断言不同（`patient` 的"empty during the wait"、
   `crash` 的"told it had left one behind"），根因同一个：100 ms 预算对上 20/60 ms 的翻转，
   机器一忙就输。预算改成 200 ms，翻转退到 10/30 ms；再往下缩翻转会变成假绿
   （管理器第一次就读到 `populated 0`，"等待"这件事根本没被测到）。
7. 每个 `fixture_open()` 都要有 `fixture_close()`。漏掉的用例在普通构建里全绿，
   只有 sanitizer matrix 会以 `SIGABRT` 报出来（`announce` 撞过：109 个测试里就它一个
   被杀，`address` 与 `leak` 两个 job 一起红，`undefined` 绿）。

## 真内核启动（QEMU）

单测能证明"我们打算这么挂"，证明不了"内核接受这个挂法"。挂载点不存在的
`ENOENT`、被 devtmpfs 遮住的 `/dev/pts`、老内核不认的 `nsdelegate`，只有真
内核才会说话。所以启动阶段另有一层：

```
tools/qemu-boot.sh                     # qemu 在 PATH 里
QEMU_ROOT=/path/to/unpacked tools/qemu-boot.sh   # 没装 qemu、也没 root 时
```

QEMU 跑 TCG，不需要 KVM、不需要 root，所以这台云主机和 CI 都能跑。没有 root 时
"解包 deb"本身有三个坑，都踩过：固件不在 `qemu-system-data` 里而在 `seabios`
（缺了 `bios-256k.bin`，QEMU 只说 `could not load PC BIOS`，看起来像内核的错）；
`ldd` 会牵出一串和 `-nographic` 无关的库（`libndctl`、`libnl-route`、`libslirp`、
`libibverbs`……），补到 `ldd` 干净为止；`libfuse3` 装在 `lib/` 而不是 `usr/lib/`
下，两条路径都要进 `LD_LIBRARY_PATH`（脚本已经两条都给）。解包目录别放 `/tmp`：
那个目录会被清，而 `.qemu-boot/fw` 里存的是指向它的符号链接。跑通的样子是一行
`qemu-boot: ok -- S0..S8 on Linux version 6.6.142-0-virt`。脚本自己
搭 64 MB ext4 根镜像、写一个 initramfs（静态 busybox + 五个模块）、把静态
二进制当 init 启动，然后按日志断言 14 个阶段逐个 `done`，并检查 fstab 的四
件事：嵌套 tmpfs 先父后子、`noauto` 不挂、`nofail` 只警告不中断、失败挂载点
下面的条目被跳过；swap 只记 notice。第二遍把 fsck 的退出码改成 4，断言 boot
停在 `S5.1`、`S5.2` 之后一步都没走。

第三件事只有真内核能证：**进度文件活过了 S4**。它住在 `/run`，而 S4 会在 `/run`
上挂一层新的 tmpfs——除非把内容在挂载前读进内存、挂载后写回，`S0`–`S3` 的记录就
被盖掉了。管理器在这次启动结束时把该文件**读回来**打成一行 `boot progress: ...`，
所以断言问的是挂载之后的 `/run`，不是我们自己的内存列表：

```
boot progress: S1 S2 S3 S3b S3c S4 S5 S5.1 ... S8 S0
```

`case` 按 `S1 `→`S2 `→`S3 `→`S4 `→`S8 的**顺序**匹配前缀，缺一个就红；
`S0` 单独断言在行尾。行尾而不是行首：`S0` 是唯一会 defer 的阶段（它要 `S3` 才
提供的 console），所以它在第二遍才被记录，排在最后。第一版断言按 `S0` 打头写，
第一次真机就红在这里（日志贴出的正是这条顺序）——断言之所以值得写，是因为它问
的是内核写下的那个文件，不是我们以为的顺序。

变异（把 S4 的 `replaces_progress_fs` 关掉）在这里表现为前缀缺失，而不是一条没人
grep 的 WARN——这正是原来那条警告的死法。

两处是特意的：

- **initramfs 用完就撤**。它只为了找到 `/dev/vda` 才挂 proc/sys/devtmpfs，
  switch_root 之前全部 umount，否则 S1/S2/S3 就变成"已经是目标态"而被跳过，
  测的就不是我们的阶段机了。
- **每次重建镜像**。上一次启动的 `/run/helmsman/boot-stage` 在 S4 挂 tmpfs
  之前是落在根上的，带着它启动会让从没跑过的阶段显示 `already done`。

这一层抓到过的真问题（单测与集成测试都看不见）：

- `/dev/pts` 被 S3 挂上的 devtmpfs 遮住，`mount("devpts")` 回 `ENOENT`。
  阶段件必须自己建目录，不能假设根文件系统里那个还在。
- 失败日志只有"the stage itself failed"时，串口上没有任何线索；`errno`
  必须同时进控制台。

客户机内核挑的是 Alpine 的 6.6 virt：devtmpfs/devpts/cgroup2/virtio 都是内建，
ext4 与 virtio_blk 是模块（由 initramfs 里的 `insmod` 负责，含 ext4 需要的
crc32c）。换内核要先确认这两点，否则要么挂不上根，要么 S3 永远没有活干。

## 挂载单元（不需要 QEMU）

`[Mount]` 单元要的"真内核"在 CI 容器里就有：`tmpfs`、bind、`umount2` 都不需要特权。
所以这一层是集成测试，不是 QEMU：

| 用例 | 断言 |
|---|---|
| `mount -t tmpfs none $d` | `hs_mount_point($d)` 真 |
| `mkdir $d/sub` | `hs_mount_point($d/sub)` **假** |
| `mount --bind $a $b` | `hs_mount_point($b)` 真，而父子 `f_type` 相同 |
| `(cd $d && sleep 30) &` 之后 `umount $d` | `failed(ebusy)`；`LazyUnmount=yes` 下成功 |
| `mount -t tmpfs none $d`，单元写 `Type=ext4` | `mounted(drift)` ＋ 一行 WARN，不自动 remount |
| `Where=` 不存在、父目录也不存在 | `enoent`，且没有建出任何目录 |
| `Where=` 是符号链接 | `symlink`，`mount(2)` 根本没被调用 |

前三条是给实现设的陷阱：第二条会让 `f_type` 判据红（`$d/sub` 的 `f_type` 与 `$d`
相同，它会说"是挂载点"），第三条同时让 `f_type` 和 `st_dev` 比较红（bind 之后
父子 `st_dev` 仍然相同）。

至于只用 mountinfo 做路径字符串相等那种做法（faro 的 `is_mount_point()`）：前三条
它都能过。差别不在"读不读 mountinfo"——我们也读，用来比参数——而在两件事：身份
`statx` 一条内核属性就答完，不必由调用方实现路径等价；以及符号链接那条约束。systemd
用 mountinfo 就明写了必须禁止 `where=` 里的符号链接，否则"记录我们就认不出来了"；
faro 用了 mountinfo 却没配这条约束，遇到符号链接会再挂一层，而我们的契约是拒载。

**没权限就 skip，不要桩。** 桩能证明状态机，证明不了内核接受这个挂法——和上面
QEMU 那节是同一条理由。这里恰好有两层可退：`tmpfs` 走 root，退一步走
`unshare -Urm`，都不行才 skip，并在 CI 日志里留一行说明为什么跳。

### 现状：原语层已经有测试（`test-mount-point`、`test-mount-opt`）

上表的前三条已经落地成 `tests/unit/test-mount-point.c` 的五个用例（`tmpfs` /
`bind` / `what-is-mounted` / `where-ok` / `fallback`），每条都真挂真卸：私有 mount
namespace（root 走 `CLONE_NEWNS`；非 root 先 `CLONE_NEWUSER` 并把 uid/gid 映射到 0，
再 `CLONE_NEWNS`），`/` 先 `MS_REC|MS_PRIVATE`。**本机（容器禁止 `CLONE_NEWNS`、允许
`CLONE_NEWUSER`）就是靠第二层跑通的**，不是 skip。

- `tmpfs`：`$d` 真；`$d/sub` 假，而两者 `f_type` 相同（`f_type` 判据在这里会红）。
- `bind`：目录 bind 与文件 bind 都判真，而 bind 之后父子 `f_type` 仍相同、文件 bind
  连"父目录"都没有（`st_dev` 与父比较在这里答不出）。umount 之后都回假。
- `what-is-mounted`：`where` 逐字节相等（不是前缀），`fstype`/`what` 取到；卸载之后
  记录消失。
- `where-ok`：`//`、`/./`、`/../`、尾斜杠、相对路径、空串全 `-EINVAL`；不存在的路径
  放行；符号链接 `-ELOOP`，且 `hs_mount_point(链接)` 是假、目标是真（不跟随）。
- `fallback`：设备号规则在普通挂载与普通目录上与 `statx` 一致——两条实现只在 bind
  上分家，这正是它只作退路的原因。

`tests/unit/test-mount-opt.c` 七个用例是纯函数表驱动：`ro,rw` 两种顺序、`atime`
家族四问（`noatime,relatime` / `relatime,nodiratime` / `noatime,diratime`）、五个
`no*` 与它们的反项、`defaults` 清五位、数据透传与顺序、`discard` 这类无值词进 data
同时报 `unknown`、`x-*` 与 fstab 词一个字节都不进 data、缓冲区不够时整条丢弃。

**变异验证**：把 `hs_mount_point()` 的 `statx` 分支换成 `hs_mount_point_fallback()`
（即回到设备号规则），`bind` 用例立刻两条红——一条"bind 之后应当是真"，一条
"umount 之后应当是假"。这个变异是本节唯一要防的错法，所以它必须能红。

### 加载层：`test-mount-unit`（不需要内核）

上面两条讲的是"挂得对不对"，这一节讲"这个文件的意思是不是一个"——全部在加载期答完，
一个 `mount(2)` 都不调。`hs_unit_load_kind()` 把语法错误放进返回值，把"意思"放进诊断，
调用方按 `diags.errors` 拒绝单元；所以断言看诊断，不看返回值。

| 用例 | 断言 |
|---|---|
| `escape-names` | `/srv/data` → `srv-data`；`/mnt/my data` → `mnt-my%20data`；`/` 无名；`sshd.service` 原样（与 cgroup 的 leaf name 是同一份实现）；缓冲区不够是拒绝而不是截断 |
| `minimal` | 只有 `What=`/`Where=` 也成立；`Type=` 缺省是 NULL（"内核决定"），不是空串 |
| `what-required` / `where-required` | 缺一个就拒，诊断点名缺的那个 |
| `where-not-normalized` | `//`、尾斜杠、`/./`、`/../` 全拒；**不静默规范化**——规范化一次等于允许两个名字指向同一个挂载点 |
| `what-not-half-a-path` | `What = srv/data` 拒（会被内核当 fs 名，答 `ENODEV`）；`What = tmpfs` 合法 |
| `name-must-match-where` | 名字与 `Where=` 不一致就报错，并把正确名字写进 hint |
| `swap-is-a-mount` | `Type=swap` + `What=` 成立且名字是 `dev-sda2.swap`；带 `Where=` 拒；`What = swap` 拒（`swapon(2)` 要的是区域不是名字） |
| `refuses-service-keys` | `[Mount]` 文件里出现 `[Service]` 拒 |
| `service-refuses-mount-keys` | 反过来也拒 |
| `refuses-unknown-keys` | `TimeoutIdleSec=` 这类"将来也许要"的键是未知键，直接拒（自动挂载不做，也不预留） |
| `options-no-remount` | `Options=` 里的 `remount` 丢弃并 WARN：reload 是唯一来源 |
| `device-wait-needs-device` | `What=` 是 fs 名时 `DeviceWait=` 没有可等的东西，WARN |
| `kind-from-suffix` | `.mount`/`.swap` 都是 `HS_UNIT_MOUNT`；`.mount` 单独不是名字 |

### 运行期：`test-mount-unit-runtime`（需要内核）

这一节把前两条接起来：拿一个只填了 `name`、`kind` 和 `[Mount]` 键的 `struct hs_service`
调用 `hs_mount_unit_start/stop`，看内核怎么说。每个用例都在自己建的 mount namespace
里跑（`CLONE_NEWNS`，不行就先 `CLONE_NEWUSER` 再 `CLONE_NEWNS`，与 `test-mount-point`
同一段准备代码），所以本机上的挂载表不会被碰；拿不到命名空间时整例 `HS_SKIP`，
**不 stub**——假内核会把"挂上了没有"用自己的记账回答回来，而这一节问的正是内核。

| 用例 | 断言 |
|---|---|
| `start-stop-tmpfs` | start 返回 0 且 `hs_mount_point` = 1、reason = `ok`；再 start 是 adopt（reason = `already`，不挂第二层）；stop 后判据 = 0；再 stop 也是 0 且 reason = `notmounted` |
| `start-makes-point` | `Where=` 的最后一级不存在时被建出来并挂上；父目录不存在不是 `-p`（下一例） |
| `start-missing-parent` | 父不存在 → 非 0 返回、reason = `enoent`、判据不成立；不做 `mkdir -p`，否则 `What=` 写错会先在 `/etc` 里长出一棵树 |
| `start-bind-file` | `Options=bind` 且 `What=` 是文件 → 挂载点建的是**文件**；bind 的 mountinfo 里 `what` 是底下的文件系统，因此不回问 drift |
| `start-bad-option` | `Options=nosuchoption` 且 `SloppyOptions=no` → `-EINVAL`、reason = `badopt`、没挂上；`SloppyOptions=yes` 时不由我们拒（reason 不是 `badopt`），选项仍转给文件系统，"`discard`"和错字形态相同，只有 `mount(2)` 分得开 |
| `start-adopts-and-drifts` | 手动挂一个 tmpfs 后再 start：同 `what`/`fstype` → `already`；换 `Type=` → 仍启动但 reason = `drift`，且**不 remount** |
| `stop-plain-dir` | 普通目录上 stop 返回 0、reason = `notmounted`（"已经没了"就是我们要的结果） |
| `reload-remounts` | reload 时把 `Options=` 改成 `ro`：`statvfs` 的 `ST_RDONLY` 上来；再 `rw` 又下去（钉住 `MS_REMOUNT` 真的在位，去掉它是红的） |
| `reload-needs-a-mount` | 没挂在那儿时 reload 是 `-ENOENT` + `notmounted`：remount 不该顺手变成一次 mount |
| `reload-cannot-change-type` | `Type=` 从 tmpfs 改成 ramfs → 返回 0、reason = `drift`、仍然挂着（超级块不换，留给 stop 加 start） |
| `stop-detaches-when-shutdown` | 打开挂载点里的文件造 `EBUSY`：`detach_ok=false` 时失败且 reason = `ebusy`；`=true`（关机）时成功且 reason = `detached` |
| `swap-needs-a-device` | `HS_SKIP`：swap 要真的块设备或带签名的 swap 文件，命名空间里没有 |
| `swap-is-a-mount` 的第三条 | swap 写 `[Service]`（`Restart=`）被拒，与 `.mount` 同一条规则：一个 `[Mount]` 段不因 `Type=` 不同而有两套重试语义 |
| `reason-names` | 13 个 reason 每个都有非空名字、且两两不同（`status` 打印这些，同一个"失败"两种拼法是等着被报的 bug） |

四个变异确认过这组能红：把 adopt 分支短路（`if (false)`）→ `start-adopts-and-drifts` 红；
让 `make_point()` 直接返回 0 → `start-missing-parent` 仍绿，但 `start-makes-point` 红
（说明第二个断言真的在测"建出来"这一步，而不是测 `mount(2)` 会失败）；
`MS_REMOUNT` 从 remount 的 flags 里拿掉 → `reload-remounts` 红；
把关机覆盖从 `EBUSY` 分支里删掉 → `stop-detaches-when-shutdown` 红。

socket 上读什么由 `test-announce` 的 `mount-words` 钉住（见"状态事件订阅"那一行），
两个变异确认过：`hs_unit_state_name()` 里去掉 kind 判断 → `test-state` 的 4 格与
`mount-words` 的 2 格同时红；`HS_MOUNT_OK` 的名字改回 `mounted` → `mount-words` 红一格。

### 整个单元：`integration/mount-unit.sh`（需要命名空间）

上面两节各自回答一半：加载层不看内核，运行期不看控制面。这一段是唯一把三件事放在
一次运行里问的：加载器读了文件，`start` 真的调了 `mount(2)`，而 socket 上说
`mounted`——然后 `stop` 真的卸了，socket 上说 `unmounted`。

它在 `unshare -Urm` 里重新执行自己（`--inside`）：管理器必须能调 `mount(2)`，而测试
不该要特权，也不该动这台机器的挂载表。拿不到命名空间就打印
`mount-unit: skipped (...)` 退出 0，**不 stub**——stub 的挂载会用我们自己的记账回答
"挂上了没有"，而那正是这一段要问内核的事。

| 断言 | 为什么不能只靠单测 |
|---|---|
| `status` 是 `<unit> mounted ok ...` 且**不含 `pid=`** | 单测钉的是格式串，这里钉的是同一个管理器进程在真挂载之后说同一句话 |
| 挂载点可写，`/proc/self/mountinfo` 里有那一行 | `mount(2)` 的返回值不是挂载，挂载表才是 |
| 订阅者收到 `EVENT <unit> mounted reason=ok`，且那一行**没有 `exit=`** | `has_process` 的来源是 `announce()` 按 kind 填，不是格式化时猜 |
| `list` 里是 `<unit>=mounted` | 列表和状态行是两条路，都会各自读错 |
| `stop` 后 `status` 是 `unmounted`，`where/probe` **消失** | 懒卸（`MNT_DETACH`）之后 mountinfo 也可能读不到，而文件内容消失才是"这层真的不在了" |
| 再 `stop` 一次是 `unmounted ok`，挂载点目录还在 | 幂等，而且目录是单元的、不是挂载的：卸掉不该删它 |
| 第二个单元写出 `Options=nosuchoption`：`start` 回 `badopt`，`status` 是 `failed badopt`，事件是 `EVENT ... failed reason=badopt`（无 `exit=`），`list` 是 `failed` | 四态的第四态第一次端到端；而 `start` 的 `FAILED` 回的是单元自己的词，不是 `dependency failed`——这里根本没有依赖 |

开始前先 `stop` 一次：单元在 boot 阶段就已经挂上了，脚本要的不是"也许挂着"，而是一个
已知的"没挂"起点。

### 挂载在飞：`integration/mount-async.sh`（需要命名空间）

`mount(2)` 通常几毫秒就回来，所以"PID 1 不阻塞"和"`mounting` 看得到"在没有慢挂载之前
只是关于代码的说法。这一段造一个慢挂载：`What=` 指向一个永远不会出现的设备、`Type=none`
加 `Options=bind`，内核立刻回 `ENOENT`，而 `DeviceWait=` 让子进程按 100ms 一步把这个
预算睡完——两秒的窗口，足够测试去戳它。

窗口里问三件事，各对应一条契约：

| 断言 | 为什么不能只靠单测 |
|---|---|
| `status` 在这个窗口里读得到 `<unit> mounting ...` | `mounting` 是"请求已进入、答案还没回"的状态；同步实现下这个窗口只有一次系统调用那么长，永远读不到 |
| 窗口里另发一条 `status <别的单元>`，**1 秒内**必须有答复 | 这是"PID 1 不等"唯一的黑盒证据：管理器若自己调 `mount(2)`，这条命令会排在那两秒后面 |
| 后台那个 `start` 最终**失败**且词是 `enoent`，`status` 是 `failed enoent` | 对外同步：客户端等到的是落点，不是"请求已受理" |
| `timeout 0.2 helmsmanctl start` 被杀死之后，单元仍然自己落定成 `failed enoent` | 客户端断开是"没人听答案了"，不是"取消挂载"；取消只有 `stop` |
| `restart` 一个挂着的单元 → `mounted ok`，`mountinfo` 里那一行在 | restart 对 `.mount` 是两次等待（卸完再挂），不是"发两个请求就走" |
| 慢挂载进行中，`start` 与 `stop` **两个客户端同时在等同一个单元**：两个都在 6 秒内拿到答复，单元落定 `unmounted`，挂载点没有东西 | 落定事件每次收敛只发一次，而等待者可以是两个（`start` 在飞时管理员敲 `stop`）。"只答第一个"的实现里，状态机全程正确、单元也真收敛了，坏掉的只有第二个连接——它会一直挂着，看起来像机器死了。这个形状只有端到端能看见 |

它还顺带钉住一条不显眼的路：单元在 boot 阶段就已经被启动过，`start` 到达时子进程往往
还在飞，`hs_supervisor_start()` 的 `-EALREADY` 分支必须回 `-EINPROGRESS` 而不是 `0`——
回 `0` 就是提前交答案（这条是写测试时抓到的真 bug，第一版 `start` 14ms 就答 `ok`，
而 `status` 还是 `mounting`）。


五个变异确认过它真能红：把 `hs_ctl_on_settled()` 回到"找到第一个匹配就答"（循环体里三处 `continue` 改 `break`）→ 双客户端那一行红，报的是 "the stop client was never answered"；`hs_ctl_reply_event()` 忽略 `has_process`（恒打印 `exit=`）→
脚本的 `exit=` 断言红，`test-control` 的 `event-line` 也红；`announce()` 恒把
`has_process` 置 true → `test-announce` 的 `mount-words` 红，脚本同样红；把
`hs_service_mount_stop()` 里的 `hs_mount_unit_stop()` 删掉 → 脚本在 `stop` 之后的
`status` 上红（顺带说明为什么下一个 start 报 `already`——它真的还挂着）；把
`do_start()` 里 `reason == HS_STOP_DEPFAILED` 的判断换回 `hs_state_is_failed()` →
脚本在 `start said 'helmsmanctl: dependency failed'` 上红。

还有一条**故意没进自动化**：`Where=` 指向一个已存在的符号链接时拒载（`reason=symlink`）。
它需要真的建一个链接，而 `test-mount-point` 的 `where-ok` 已经把
`hs_mount_where_ok()` 的 `-ELOOP` 钉住了，加载期只是把它接上去——重复造一个同样
结论的夹具，只会多一处要跟着改的地方。

### 挂载途中收到 `stop`：`test-mount-supervise`（需要命名空间）

`mount-async` 问的是"客户端在等的时候管理器还在不在转"，这一节问的是同一段时间里
**第二个请求**发生了什么。前面几节都没法回答它：`test-mount-unit-runtime` 直接调同步层，
根本没有"在飞"这个状态；`test-mount-supervise` 因此走 `hs_supervisor_start/stop` 这两个
客户端入口，再用 `hs_loop_run` 跑到落定。

| 用例 | 断言 |
|---|---|
| `stop-during-mount` | `start` 回 `-EINPROGRESS`（孩子已在飞，答案还不存在）；紧接着 `stop` 也回 `-EINPROGRESS`，状态是 `STOPPING`；循环跑到落定后状态是 `STOPPED`、`hs_mount_point()` 归零、reason 是 `ok`/`notmounted` 之一（挂载真做成了，只是没人要它） |

变异确认过：把 `hs_service_mount_stop()` 里 `mount_stop_pending = true` 那一行删掉，
用例在 10 秒看门狗上红，三格断言一起红（`!timed_out`、`state == STOPPED`、
挂载点归零），报的是"卡在 unmounting 且挂载还在"——正是 `HS_EV_STARTED` 在 `STOPPING`
下非法的那条死路。夹具里 `[Mount]` 的字符串要 `strdup`：配置释放会 `free()` 它们，
指字面量时 glibc 报的是 `free(): invalid size`，错在夹具而不在被测代码。

### 夹具里的 pid 不能是"我们自己"

`hs_scope_pids()` 按设计丢掉本进程的 pid（没人有权结束 PID 1 或它自己）。于是夹具里写死一个假 pid（`903`）就有一个必然踩中的窗口：容器里 **测试进程自己的 pid 恰好是 903** 时，整张子树的列表读出来是空的，没人被信号，而失败信息长得像"清扫没动手"，不像"夹具点名了自己"。`test-scope-cgroup` 的 `fp()` 就是这条规则的写法——假 pid 与 `getpid()` 相同时挪开 100000，写进 `cgroup.procs` 的那份用同一个函数，断言里也是它。CI 的 alpine 容器里连中两次（`scope_cannot_leave` 的 `terms`/`kills` 都是 0）。这条不是靠推理定的：把测试进程推到 pid 903 再 exec——`unshare(CLONE_NEWUSER)` 写 uid/gid 映射，再 `unshare(CLONE_NEWPID|CLONE_NEWNS)`，在命名空间里先 fork 901 个短命子进程把 pid 烧到 902，最后一个 exec 测试——旧二进制就在同两行上红，新二进制九例全过。本机直接跑永远复现不了，因为本机的 903 是别的进程。

## 发行版矩阵（`release-matrix`）

手动触发（`workflow_dispatch`，带 `ref`），14 格：ubuntu / arch（含 `menci/archlinuxarm`）/ alpine / chimera × x86-64 / arm64，前三个发行版 gcc 与 clang 都有，chimera 只有 clang（它没有 gcc 包）。每格一个 `--privileged` 容器，`-O3` + 整程序 LTO + `-Werror`，跑完全部测试。它比 `distro-ci`（每次 push、`-O2`）慢且严，是发版前手点的那一道，红是工作项而不是主干坏了。

**红的时候先看诊断摘要，不要先看日志。** 每格失败会把"哪个测试红了、它死在哪个函数、以及三个旋钮各自的结论"写进 run 页面（`evidence/summary-*.md`，由 `Publish the diagnosis` 步骤贴上去）。三个旋钮是 `-O2`+LTO、`-O3` 无 LTO、`-O3`+LTO 动态链接——**有几个红，说明是谁的错**：

- 只有一格红（比如只有 `-O3`+static），是这一格的组合问题，看编译器。
- 三格全红，与优化、LTO、静态链接都无关，回去看代码或测试自己。

**但先确认它们真的跑过。** 这三格曾经一个测试都没跑，却照样报 "still red"：从日志里抓出来的是 meson 的显示名 `unit - helmsman:file`，而 `meson test` 既不收这个形式、也不收 `unit:file`，它收裸名加套件过滤——`meson test --suite unit file`。显示名有两种拼法（meson 1.4 之后是 `unit - helmsman:file`，更早是 `helmsman:integration / cgroup-scope`），脚本两种都拆。没跑的旋钮和跑了但失败的旋钮，在摘要里长得一模一样，所以矩阵第一次全红那天，"与旋钮无关"这个结论实际上不是旋钮说出来的。现在的判据不看名字解析成不成功，只看这次运行有没有产出 `<n>/<m> <名字> <结论>` 那样的进度行：没有，就是 `DID NOT RUN`（配置失败、构建先失败也归这里），摘要末尾再补一句"至少有一个旋钮没跑"。

**一个旋钮的结论属于名单里的每一个测试，不属于最后一次运行。** 旋钮对失败名单逐个跑，早先取的是 `while` 循环的 `$?`，也就是最后一个测试的状态：三个失败里修好两个、剩下一个还红，这一格会被报成 `GREEN`——诊断错在唯一不能错的那个方向。现在每跑一次记一次失败，全部通过才算通过；名单里若出现拆不出来的名字，该旋钮跑整套并标 `FULL SUITE FALLBACK`，不冒充"某一个测试的结论"。这条和上面两条一样由 `tests/tools/diagnose-names.sh` 守着：桩 meson 造出"最后一名通过、第一名失败"的名单，把聚合退回 `$?` 立刻红。

**红不只长一个样子。** 结果词除了 `FAIL` 还有 `TIMEOUT`、`ERROR`、`INTERRUPT`，脚本一并抽出来。早先只认 `FAIL`，于是某格若死在超时上，旋钮拿到的是空名单、报"nothing to narrow"——读起来像"没什么可查"，其实是"什么都没查"。

真正给 `test_write_short` 定案的是另一种证据：`3ce0cb5` 只动了那个夹具（`static char buf[256 * 1024]` 配 `sizeof(buf)`），红→绿之间没有第二个变量。改一处、只改一处、绿了——这比任何组合矩阵都硬。`-flto-partition=one` 一度是这件事的嫌疑犯（"同一 flag 在 glibc 全绿，在 musl 上把 `unit-file` 编成 `SIGILL`"），但没有任何一次测量支持过它，倒有一次反对：`946ffa7` 把 gcc 侧换成 `-flto=2` 之后，同一格、同一用例照样 `killed by signal 4 SIGILL`。真正的变量是夹具——它一改，flag 一个没动，格子在 `3ce0cb5` 上绿。`-flto=2` 今天仍留在 gcc 那一侧，理由是 jobserver 与那句 `lto-wrapper` 警告，与误编译无关。

三个"看着像 bug、其实不是"的形态，都已经在实现里处理过：

- **`docker exec ... sh -euc '...'` 里的撇号**。注释里一个 `compiler's` 就把单引号字符串提前闭合了，后面的行全部跑在 runner 上，`meson setup` 明明已经成功，构建步骤却在 1 秒内死在 `EXPECTED_ARCH: unbound variable`。容器脚本因此放在 `tools/release-cell.sh`，传的是路径。
- **`lto-wrapper: warning: using serial compilation of N LTRANS jobs`**。ninja 不提供 GNU make jobserver，gcc 想并行做 LTRANS 时只能串行并提示一句，命令行关不掉（`-flto=N` 仍要 jobserver，`-flto=jobserver` 要一个我们不存在的 Makefile）。门禁逐字让这一句，别的 `warning:` 照样红，且这句仍打印、仍进摘要。门禁是"零诊断"，不是"零字母 w"。
- **日志里的测试名不是 `meson test` 的选择器**。显示名（`unit - helmsman:file`，或更早的 `helmsman:unit / file`）不能回喂给 `meson test`，它只收 `--suite <套件> <测试>`。派生这个名字的那段解析，现在由 `tests/tools/diagnose-names.sh` 在提交门上守着：它从 `release-cell.sh` 里抽出真函数、喂 meson 形状的假日志，并拒绝任何"还是显示名"的返回值。加这道门是因为同一处错误已经换两个方向各来过一次——先按空格拆参数，后把显示名当选择器——而两次都表现成一句读起来很像结论的沉默。

## 模糊测试

- 独立工作流 `fuzz.yml`，**只在手动触发时跑**，可选目标与时长（60–3600 秒）。
- 提交路径上只有 `fuzz-build`：编一遍、种子跑 200 次，防止目标腐化。
  按提交跑几分钟 fuzz 的收益接近零，还会把 fuzz 变成人人忽略的红叉。
- 语料跨次累积（`actions/cache`），种子在 `tests/fuzz/seeds/` 里随仓库走。
- 抓到的崩溃输入一律存进种子目录，永久回归。
- 矩阵里是四个目标：`clock`、`log-fields`、`ini`、`ctl`。早先 `matrix.target`
  只有前两个，`ini`/`ctl` 的 harness 编得出来却没有任何一次 workflow 跑过它们，
  而 `all` 只是那两个的别名——一个"选全部"的按钮，选中了一半。
  `tests/fuzz/meson.build` 的 `fuzzers` 列表本来就是四个，补齐矩阵不需要改配方。
  值得记的是这条缺口是怎么活下来的：**一个 harness 只要没人跑，"它还编得过"
  就会在第一次头文件改动后悄悄过期**，而且过期时没有任何一格会红。所以补齐之后
  顺手用 gcc 侧 `-fsyntax-only -Werror` 抽查了四个 harness，确认它们与当前头文件
  仍然兼容。

## 变异：让断言有牙

- `tools/mutate-state.py` 把状态机按语义拧坏十二次（幂等变成 `-EPERM`、
  `exec-failed` 与 `start-failed` 互换、`stop` 之后仍然重启……），每一次都要求
  `tests/unit/test-state` 变红。跑法：`python3 tools/mutate-state.py`，约半分钟。
- 两种失败含义相反，脚本分开报：**survived** 是测试真的漏了；**broke** 是变异
  本身编不过、或它要找的源码文本已经搬走——改变异，不要改测试。每段原文都要求
  "恰好出现一次"，重构挪了代码它就报错退出，不会静默地什么都没改却宣布全绿。
- 实测（2026-12-16）：在矩阵加上 `reason`/`flags` 两列之前，同一套变异有
  **2 个 survived**——`dep-failed-records-no-reason`（`stopped` +
  `dependency-failed` 不记 reason，`status` 于是分不清"依赖失败"和"从没被要求
  运行"）与 `stop-request-still-restarts`（`stop` 之后 `Restart=always` 照样把
  单元拉起来，正好是契约里禁掉的那件事）。两条都被注释写着、被代码做着、
  没有被任何断言看着。加列之后 12/12。
- 矩阵每格四条断言：答案、去向、reason、`stop_cause`。三个布尔合成一个枚举后，
  一格只比较一个 cause；`preset`/`flags` 两列仍然存在，但里面的位现在是
  "这一格要置哪个 cause"，`cause_of()` 负责翻译，测试因此比三个布尔时期短，
  断言反而更严：`started + STOP` 和 `started + DEP_FAILED` 这两格过去
  只能断言"没有 flag"，现在能断言 cause 分别是 `request` 与 `dep-failed`。
  断言数 135 → 354，格数 44 → 45（多的一格是 `killed` 与 `escalated` 的分界）。
- 同一张表里允许同一个 `(状态, 事件)` 出现多行：`exit 3` 与 `exit SIGKILL` 是
  同一格的两个答案，契约对两个都有效。

## 跳过必须留痕

- 跳过的测试打印 `SKIP <名字>: <原因>`。shell 侧用 `exit 77`，C 框架侧由
  `HS_SKIP` 打印同一格式。
- 门禁 `Every skip states why it skipped`（`ci.yml` 的 hygiene job）：凡出现
  `exit 77` 的测试文件，必须含一次 `echo "SKIP `。
- **`meson` 的 `Skipped:` 计数看不见 C 框架里的跳过。** 一个二进制里十三个
  用例、其中一个 `HS_SKIP` 掉，进程仍然 `exit 0`：这一格在 run 页上是绿的，
  `Skipped: 2` 里也不含它。本机实测到的就是这一种——`meson test` 报
  `Skipped: 2`，而日志里有三条 `SKIP`，`swap-needs-a-device` 正是被 meson
  记成 OK 的那条。
- 因此 CI 不信那个计数，改从日志里数 `^SKIP ` 行并贴进 step summary
  （`ci.yml` 的 `Record what was skipped`，`if: always()`）。一个长期在某架构上
  跳过的内核测试，从这一步才看得见——它不会让任何一格变红。
- 不要把 C 框架的 `HS_SKIP` 改成 `exit 77`：那会把"十三个里十二个通过"
  报成"整个二进制跳过"，用一次更亮的红换一次更响的谎。

## 覆盖率

- `gcovr --root . --filter 'src/'`（与 CI 同一条命令、同一个分母：从仓库根算，
  `src/` 按 CI 的分母计），行覆盖率门槛 **85%**，当前实测 **85.2%**（9688/11371 行；本地 gcc 11，CI 的 gcc 13 计数略高，
  行数以每次 CI 报告为准）。
  另有一个更宽的口径 `gcovr -r ..`（把头文件与测试也算进分母），数字更高但没有
  意义上的可比性，对外只引用前者。
- fork 之后不 `exec` 的代码，gcov 看不见：计数在 `atexit` 时才落盘，而 helper
  子进程故意用 `_exit` 跳过 `atexit`（理由在 `hs_helper_spawn` 里），于是它执行
  的每一行都读成未覆盖。这段用 `GCOVR_EXCL_START`/`GCOVR_EXCL_STOP` 标出来，
  注释写明理由——它的行为由 `test-helper` 的用例断言，不是没人测。
  别改成让子进程调 `__gcov_dump()`：父子写同一个 `.gcda` 会留下 gcov 判定为
  损坏的文件，整个文件读成 0%（实测过，覆盖率构建下的 `integration mount-unit`
  也跟着翻）。
- 门槛只升不降。为让某次改动通过而下调门槛，等于把测试当装饰。

## 与 dinit 的对照

dinit 的测试约 8000 行（`src/tests/`：`loadtests` / `proctests` / `cptests` /
`test-dinit`、10 组测试服务目录、一个 fuzz 骨架），按模块逐个用例覆盖，
并用真实 fork 的子进程测监督行为。

helmsman 当前（M3 前三块完成）：

| 维度 | dinit | helmsman |
|---|---|---|
| 测试代码量 | ~8000 行 | ~6000 行（测试:产品 ≈ 0.72:1） |
| 真实子进程 | `proctests` 直接 fork | `supervise.sh`：真 fork、真信号、真收尸 |
| 控制协议 | `cptests` 起真 dinit 走 socket | `test-control`（10 例）+ `integration/control.sh`（真 socket、真进程：list/status/start/stop/signal/setenv/env/shutdown）|
| 依赖调度 | `proctests` 里多服务依赖 | `test-deps`（18 例）+ `test-graph`（9 例）+ `dep-failure.sh`（真管理器，真崩溃）+ `boot.sh`（真多单元） |
| 代际交界（重启/排队启动） | `Restart=` 与 `systemctl stop` 的相互作用 | `test-restart`（5 例：`STOPPING` 里的 `start` 返回 `-EBUSY`、不打断停止、停完起来；三条并发 `start` 只产生一个后继且 `start_pending` 归零（数单位启动时追加的行数，正好 2）；`start` 取消已武装的重启定时器并立即启动；`start_pending` 不被 `RestartSec=5000` 拖延；重启在途不传播给依赖方）。**`stop` 不触发 `Restart=`**（`HS_STOP_TERMREQUEST` → 不重启，systemd 的 `forbid_restart`），这条由 `start_cancels_armed_restart` 末尾的 `settled` 断言钉住 |
| 停机窗口里的 `start`：排队、取消 | `systemctl start` 等 job 完成（我们没有 job，但等待语义照给） | `stop-restart.sh` 两格：单元还在 `stopping` 时 `start` **同步**等它落地——返回后紧接着的 `list` 必须已经是 `started`（早答一格就红，那是"替一个还没尝试的启动许诺"）；同一请求被后来的 `stop` 取消时答 `the start was cancelled by a stop` 且非零，不是 `ok`。`mount-async.sh` 第 5 格是这条的边界：`mount(2)` 已经在飞的 `start` 不走"排队"这条路，两个客户端各拿 `ok`——答案属于那次尝试，不属于排队。第三格是：请求已经交给 helper、`stop` 在它后面到达，落定后必须答 `the start was cancelled by a stop` 而不是 `ok`（`mount-async.sh` 第 5 格，`attempted-start-reads-as-ok` 钉住）。第四格是 `cancel <id>`：两个客户端排在同一个停车位后面（`list-jobs` 里两行 `phase=queued`）、`cancel` 其中一个，两个都必须拿 `the request was cancelled` 且非零，而且停机落定后单元**不能**再被拉起来（停车位是撤掉的，不是推迟的）。变异：把 `hs_ctl_on_state_word()` 的判定改成 `state != STARTED 就答` → 第一格红；把 `queued` 位恒置假 → 第二格红；`cancel-leaves-the-park` → 第三格红（`patient.service=stopped never appeared`）；`cancel-answers-one-waiter` → 第四格红（另一个客户端等到的词不是它自己那句）；`cancel-forgets-the-mark` → `mount-async.sh` 第 6 格红（在飞的挂载被取消，客户端拿到的却是那次 `mount(2)` 的判词）；`park-survives-a-join` → 第五格红（`RunStop=` 还在跑时排队并取消，落定后单元却起来了）；`park-number-per-request` → 第三格红（两行 `phase=queued` 指向两处 `park=`，而停车位是单元的）。第五格是 `cleaner.service`：`RunStop=/bin/sh -c 'sleep 1.5'`，主进程一毫秒就没了，窗口里唯一在跑的是清理子进程，`stop` 在那里只是"加入" |
| `list-jobs`：管理器还欠的 job | `systemctl list-jobs`（它的 job 有自己的状态机，我们没有） | `test-control` 的 `list-jobs`（13 断言：动词解析与无参、`list-jobs data.service` 被拒、`hs_ctl_verb_name()` 给出 `list-jobs`，以及 `hs_ctl_list_done_word()` 的四种词——`none` / `units listed` / `no jobs` / `jobs listed`） + `stop-restart.sh`（排队中的 `start` 是一行 `verb=start unit=patient.service phase=queued`，`why="waiting for a stop to finish"` 与 `status` 的同一句话逐字相同、`age=` 有数；答完之后表是空的，答案是 `no jobs` 而不是 `none`） + `mount-async.sh`（`mount(2)` 在飞时是 `phase=running`：已经尝试过，答复在子进程手里；**第 4 格接着杀客户端**：`sleep 0.1` 后 `list-jobs` 仍见这一行且行尾是 `unattended`，日志有 `the client left, the job goes on`，落定后日志里有 `start … result=failed reason="enoent"`——job 的寿命不属于连接，结局也不只属于那个 socket） + `tools/mutate-jobs.py`（29 变异：号码不发（表是空的一片）／相位从 hold 猜而不从单元读（排队被印成 running）／翻转点读晚一代（在飞的 `mount(2)` 被印成 `queued`）／翻转点不写（`begun_gen` 停在原地，同上）／空表借用 `list` 的词／`detach-frees-the-job`（客户端一走 job 跟着死，`list-jobs` 说 `no jobs`）／`outcome-line-left-out`（不写结局行）／`unattended-left-unsaid`（没人听也不说）。最后三条由 `mount-async.sh` 第 4 格判；`restart-says-start`（restart 的启动半程被印成 start）由倒数第二格判；`cancel-needs-a-listener`（取消要求还有人听）由末格判——客户端被杀后另一个连接按号取消，单元不许被拉起来，结局行说的是 `the request was cancelled`） + `job-capacity.sh`（**容量边界**，三个数一起钉：job 表 32、连接 8、helper 8，所以表满只能由排队中的启动和没人听的 job 堆出来）：31 个排在一次停机后面的启动 + 1 个 `DeviceWait=8s` 的挂载 = 32 行且全部 `unattended`；第 33 个请求答 `no room for another job` 且**它的单元一次都没被碰过**（`late.service` 仍是 `stopped`）；拒绝之后表还是原来那 32 行（去 `age=` 后逐字比较）；`cancel` 掉那个在飞的挂载，行数落到 31 之后同样的请求被接受（单元真跑到 `failed`）。变异 `refusal-leaves-the-start-running`（拒绝时仍旧把启动跑掉）由第二格判，`settle-answers-what-the-command-holds`（不做 `handed` 保护，回调与命令各答一次）由 `semantics.sh` 第 7 格判） + `activation.sh`（**没有请求者的启动也有结局行**，`src/service/outcome.c`，一次 8 格：`boot` 成功与 `boot` 的 `exec-failed`、`Gate=` 垫底、`Ask=`、连接、定时、重启策略各一行且**恰好一行**（`once` 比对次数，多写一次就红）；一次性 unit 跑完就消失，所以"没有任何等待标记"被读成"这次启动发生了"而不是"没起来"——把干净的退出读成故障是 `oneshot-read-as-a-failure` 钉的那一格；客户端自己要的启动**没有** activation 行（`silent`，它的真相是 job 的行）；停在 `Conflicts=` 上的请求在等待期间和落定之后都**不准**说话（`activation-reports-a-wait` 把"还没开始"写成"失败"）。变异：`activation-line-left-out`（不写行）／`activation-cause-lost`（原因全印成 `boot`）／`gate-start-forgets-the-cause`（门控把需求当成客户端的启动来起）／`activation-reports-a-wait`／`oneshot-read-as-a-failure`，五条均由它判） |
| `list-done [n]`：结局的读法 | 无（systemd 只在 journal 里留结局，`list-jobs` 只答还欠的） | `list-done.sh`（9 格，`src/service/outcome.c` 的环 + `waits.c` 的答）：空环／一次成功的 `start` 是 `JOB id=N verb=start unit=… result=ok age=Nms`，而且 `age=` **必须等于日志里那个 job 的 `age=`**（视图与日志对拍，不是各写一遍）／被拒的 `start` 带 `reason="no such unit"`，与日志逐字相同／开机激活以 `ACTIVATION … cause=boot` 出现在**最旧**的一端，且激活行**没有** `verb=`（它不是谁的请求）／`list-done 1` 拿到的是全表的**最后**一行、`list-done 2` 是最后两行（计数是窗口不是过滤器）／`0`/`17`/`999`/`3x`/`-1` 全部被拒且**点名上限**，拒完之后再问一次，环逐字不变（拒绝不消费、不重排）／排队中的请求**不在**结局里，且读一次 `list-done` 不能把它从 `list-jobs` 里拿走（两张表各管一时态）／`cancel` 之后那一行是 `result=failed reason="the request was cancelled"`／环满 16：再堆 20 次结束，正好 16 行、第一行是第 `n-15` 个、最后一行是最新的（窗口可断言），`list-done 16` 与默认答案一致。变异 `finish-filed-nowhere`（说了不归档）／`done-count-parsed-not-honoured`（`list-done 1` 给全表）／`done-rows-newest-first`（顺序反了）／`ring-head-never-wraps`（写指针不回绕）／`done-count-unbounded`（0 与 17 被接受）／`a-request-filed-as-an-activation`（请求的结局被归档成机器的），六条均由它判。`test-control` 另有 `list-done` 的 11 断言：无参解析、带号带计数、`list-done 3 data.service` 被拒（没有过滤这回事）、`hs_ctl_verb_name()`，以及"要不要参数 / 能不能省"两个问题的答案是"要 / 能"。 |
| 停止期间的退出语义 / 启动预算 | systemd 的 `TimeoutStartSec=`、`forbid_restart` | `test-supervise` 新增三例：`stop-records-crash`（停止期间 `exit 3` 不是"停住了"——记录为 `exited-nonzero`，`Restart=on-failure` 因此把它拉起来，重启计数为 1；脚本只用 builtin 忙等，因为 shell 在等前台子命令时会把 trap 推迟到命令返回，那样测的就不是"因为停止才退出"）、`start-timeout`（`oneshot` 超 `TimeoutStartSec=30ms` 后被 `SIGKILL`，状态记 `timed-out`、`last.term_signal` 是 9、不触发重启）、`start-timeout-not-reached`（按时结束的 `oneshot` 不被碰，且定时器句柄归零——陈旧定时器不能打进下一次启动） |
| 从未跑起来的启动也算失败（"重试"） | systemd 的 `Restart=` 同样覆盖 `ExecStartPre=` 失败 | `test-exit-status` 的 `retries-a-start-that-never-ran`（7 断言：`exec-failed`/`start-failed`/`timed-out` 三种"主进程还没出现"的原因在 `on-failure` 下都是 `HS_RESTART_NOW`、在 `no` 下都是 `NONE`、同一个 `RestartLimit=` 会 `GIVE_UP`——重试不是第二个键，是同一个问题早问一代） + `exec-pre.sh` 的 `retrying.service`（端到端：`RunBefore=` 每次失败，尝试次数正好 3（首次 + 两次重试），日志出现 `giving up after 2 restart(s)`，主进程一次都没跑；同一脚本里没有 `Restart=` 的 `broken.service` 一次都没被重试） |
| `.timer` 定时触发 | 后缀定 kind、五个触发器、`OnCalendar=` 完整语法 | `test-calendar`（文档里的全部规范化例子逐条比对、非法输入、严格大于、闰年/月末/跨月/星期跳周末、亚秒步长）；`test-timer`（名字双向映射、kind 识别、`AtBoot=false` 下的触发器、无触发器/坏日历/触发器写进 service 的拒绝）；`timer-activation`（真管理器：`OnActiveSec=` 与 `OnBootSec=` 各触发一次、`OnUnitActiveSec=` 周期重复、停止 timer 后不再触发、无同名服务的 timer 只警告）；`timer-persistent`（真管理器：无 stamp 时补跑、2020 年的 stamp 补跑、刚写过的 stamp 不补、`Persistent=no` 不补、补跑后 stamp 被刷新、重启 timer 单元不重复补） |
| `.socket` 按需激活 | 后缀定 kind、地址解析、fd 经 `$LISTEN_FDS` 传 | `test-socket`（名字双向映射、`hs_unit_name_normalize` 不吞 `.socket`、kind 双向校验、`bind` 的四类坏地址、`0600`/`0666` 两种模式、非阻塞）；`socket-activation`（真管理器：socket 单元自动绑定、第一/第二个连接各得到一次 `pong`、服务读到的 `LISTEN_FDS=1` 且 `LISTEN_PID` 不是管理器、oneshot 停止后 `socket` 仍是 `started`、`stop` 后 socket 文件消失）；`socket-exec-failure`（`Run=` 指向不存在的程序：1.2 秒内 2–8 次、放弃只报一条、放弃后静默、管理器仍在应答）与 `socket-start-failure`（程序是好的、`RuntimeDirectory=` 建不出来：`start-failed` 同样必须进退避，等的是"放弃"那一行而不是日志计数——旧行为每轮清零计数，永远等不到） |
| `Ready=notify` | `$NOTIFY_SOCKET` 的 systemd 协议 | `test-supervise` 两例 + `tests/helpers/notify-ready.c`：`notify-ready`（服务 `starting`、别人 pid 发的 `READY=1` 被拒、服务自己的 `READY=1` 让它 `started`；helper 通过 `HS_NOTIFY_READY` 找到，不写死构建路径）、`notify-never-ready`（从不说话的 `notify` 服务被 `TimeoutStartSec=` 收掉，记 `timed-out`、`signal 9`、fd 归零） |
| 阻塞调用移出进程（helper） | 无（systemd 为 `mount(2)` 专门 fork helper，理由同样是"PID 1 永远能收尸"） | `test-helper`（7 例：真 errno 穿过管道而不是八位状态；子进程先死记 `-EIO` 而不是成功；调用跑在另一个进程里且它写的东西不会回到父进程；两个在飞可任意顺序认领；未注册的 pid 不被认领；缺参数被拒；子进程看不到父进程打开的描述符——这里没有 `exec`，`FD_CLOEXEC` 不会生效，不显式关闭的话一个卡住的 helper 会一直持有控制 socket）+ `mount-async`（真管理器：`DeviceWait=` 把 `mount(2)` 拖成 2 秒，`mounting` 在此期间读得到、同一时刻别的命令照常应答、客户端断开不取消挂载、答案仍是 `enoent`、`restart` 是两次等待）+ 挂起表的生命周期只有两条规矩：连接走了清表项、操作继续；一次收敛答复**所有**等这个单元的连接（`mount-async` 的双客户端一行就是它）；`hs_helper_kill()` 只认 `SIGKILL`——`SIGTERM`/`SIGINT` 被 supervisor 为 signalfd 屏蔽，没有 `exec` 的子进程继承了这份 mask，发过去只会静默地停在待处理里（`helper.h` 写了这条） |
| 模糊测试 | 单文件骨架 | 独立工作流 + 种子语料 + 已抓到真 bug |
| 故障注入 | 无 | 有（分配器接缝） |
| 虚拟时钟 | 无 | 有 |
| 运行时加载 | 无（dinit 只有启动期加载） | `test-loading`（4 例：加载不启动、重名拒绝、解析拒绝带行号、卸载的三类拒绝） |
| 安装（enable/mask） | 无 | `test-install`（14 例，全部在临时目录里：`/etc` 覆盖 `/usr/lib`、相对/绝对链接目标、重复 enable 幂等、`WantedBy=` 缺失拒绝、mask 拒绝真文件、unmask 只删自己的链接、扫描去重排序）+ `integration/units-dir.sh`（真管理器：`.wants` 链接拉起单元、mask 的单元不加载、控制面 enable/disable/mask 真改磁盘） |
| `RunStop=` | 无 | `test-load` 的 `exec-stop`（与 `Run` 同一套引号、相对路径拒绝、未闭合引号在加载期报、internal 只警告）+ `integration/exec-stop.sh`（顺序：写入文件是 `stop` 在前 `term` 在后，即命令确实跑在信号之前） |
| Run 切分 | 只按空白、拒绝引号 | `test-cmdline`（11 例：分组、半个词引号、单引号字面、`\"` 与 `\\`、未知转义保留反斜杠、空参数、未闭合拒绝、参数上限） |
| 依赖停止边 | `depends-on` 连带停 | `test-deps`：`Bound=` 连带停、`Gate=` 停依赖不停自己、`Follow=` 只停不拉——外加四例钉住"失败也是停止"：`requires_failure_keeps_dependent`（Requires 目标崩溃，依赖方照跑）、`binds_to_failure_takes_dependent`（BindsTo 目标崩溃，依赖方停）、`part_of_failure_takes_dependent`（PartOf 目标崩溃，依赖方停）、`restart_pending_does_not_propagate`（重启在途不算停下，子树不被拆）。崩溃由真的 `sh -c 'sleep 0.05; exit 3'` 制造，不是伪造状态 |
| 依赖层的天花板与拒绝 | 无 | `test-deps-limits`（4 例，与 `test-deps` 分开：那些问"依赖是什么"，这些问"记不下来时怎么办"）：`too_many_dependents`（17 个 `Bound=` 打一个目标，`link_deps` 返回 `ENOSPC`、表里正好 16 个；停目标后**前 16 个跟着停、第 17 个照跑**——上限的代价被写清楚，而不是靠"应该不会有人这么写"）；`null_guards`（`link_deps`/`deps_gate`/`start_with_deps`/`stop_dependents`/`fail_dependents`/`deps_notify` 的缺参调用一律不动作、不改状态）；`milestone_failure_blocks`（`Reach=` 目标当场 `exec-failed`：依赖方在同一次 `start` 调用里就拿到 `-HS_EDEPFAILED`，记 `dependency-failed`、`waiting_deps` 为假——**这条钉住了曾经会永久停靠的那条路径**）；`requires_mounts_for_limits`（超长路径与装不进名字的路径只跳过，第 17 条依赖被 `ENOSPC` 拒绝并置 `dep_missing`）。变异：去掉 `wait_for()` 里启动后的重读 → `milestone_failure_blocks` 4 格红；把反向边上限去掉 → 越界写、断言红并崩溃 |
| 依赖反查（`GatePath=`） | 无（systemd 有，按 `Where=` 反查） | `test-deps` 的 `requires_mounts_for`（17 格）：`/srv/data/main` 自己没单元，但它上面两级各有一个 `.mount`，**逐级往上走**才能找到；同一父目录被路径和祖先各带出一次要**折叠**；`/mnt/my data` 只认转义后的 `mnt-my%20data.mount`（写 `Gate=` 的那套名字）；没人挂的路径与相对路径**只跳过不失败**（`dep_missing` 必须为假）。三个变异各红一次：去掉往上走 → 3 格红；去掉 `has_service()` 去重 → 1 格红；把转义换成字面名字 → 3 格红 |
| 环境层叠 | 无独立用例 | `test-mgenv`（3 例）+ `integration/control.sh` 两个 oneshot 服务验证 `setenv` 生效与 `Environment=` 覆盖 |
| 容器判定 | 无 | `test-virt`（11 例，假根目录造出六个探测点的每一种组合：宿主文件、pid 1 的空 `container`、自有标记、`/proc/1/environ`（含一个把 `container=` 放到 6 KB 处、一个让键名压在 512 字节块边界上的用例——`environ` 没有长度，定长缓冲会把"变量在后面"读成"没有证据"）、两个 dot 文件、pid namespace inode、chroot、initrd）|
| 阶段机 | 无 | `test-stage`（11 例：顺序、precheck 跳过、容器跳过、exec/verify 失败与记录、续跑、`S5`/`S5.1` 整行比较、**DEFER 后重试并补记录**、**永远 DEFER 则不记录**、**进度跨 `/run` 挂载保留**、**挂载失败不改进度**）+ `test-sys` 的 `console-precheck`（缺 console 返回 DEFER、有 console 且不是 fd 1 则执行）+ `integration/early-boot.sh`（失败不退出、失败不记成完成、DEFER 不记录且重跑重试、有 console 时 S0 记录并把输出接过去、非 PID 1 在一切之前被拒且不建任何文件）|
| 挂载边界 | 无 | `test-virt` 的 `may-mount-root`：PID 1 / 容器 / 私有 mount namespace / `--root=` 四者任一才放行，普通宿主进程一律拒绝 |
| 环境校验 | 无 | `test-load` 的 `environment-names`：空名、带空格的名、数字开头的名、空值合法、超出 64 条，与 `setenv` 同一套规则 |
| 服务输出捕获（`catlog`） | 无（dinit 不捕获） | `test-ring`（4 例：初始化与越界参数、溢出丢弃计数、tail 只给最新的、反复回绕后仍按序）+ `test-catlog`（5 例，真子进程：stdout 与 stderr 都进环且字节不变、短缓冲只切旧的一侧、超 32 KiB 时丢弃计数上升且保留最新的、不存在/从未捕获/参数为空、进程退出后仍能读到"最后的话"）+ `integration/catlog.sh`（控制面：两行原样回读、`catlog unit 4` 取尾、空日志、不存在单元、非法字节数）+ `subscribe.sh` 里的 `catlog_stuck.py`（32 KiB 二进制、客户端一个字都不读：管理器必须在队列满时断开它，之后 `list` 照常） |
| `status <unit>` 的行形状 | 无 | `test-control` 的 `unit-line`（6 格：服务行仍是 `state reason pid= restarts= install=`，等着的单元再追加 `wait="…"`——`waiting_deps` 一格、`start_pending` 压过 `waiting_conflicts` 一格，后两格同时钉住”只在有话说时才多一个字段”；`install=` 读不到时写 `unknown`，不是留空读成"没装"；`.mount` 行只有 `state reason install=`——`mounted eperm` 与 `failed eperm` 两格并排钉住"文件系统没有 pid 可打"。变异：把 mount 分支短路成服务行 → 2 格红） |
| 状态事件订阅（`subscribe`） | 无（dinit 有 `--subscribe`，但只报服务状态，不报日志） | `test-control` 的 `subscribe`/`event-line`/`out-queue`（动词解析、事件行的字段与拒绝半行、出队缓冲的整行 append/压缩/满） + `test-announce` 的 `events` 与 `mount-words`（internal 启动与停止各一行、exec 失败派生 `failed`、撤掉 sink 后同一路径不出声；`.mount` 的四个词 `mounted`/`unmounted`/`mounting`/`unmounting`、reason `already`/`ok`/`ebusy`/`eperm`、没挂上时报 `failed` 而不是让订阅者自己从 errno 推）+ `test-state` 的 `unit-words`（7 格：`.mount` 四个词，service/socket/timer 与转移表一致）与 `reasons` 的 `start-failed`（启动在进程之前就失败——目录、socket、挂载——有自己的词，且与 `exec-failed` 一样算失败） + `integration/subscribe.sh`（两个订阅者都收到且按迁移顺序、`boom` 的 `failed ... exit=3 signal=0`、普通命令不被事件污染、订阅者断开后管理器照常、`shutdown` 时队列仍能写出；还有一个"不读的订阅者"由 `slow_subscriber.py` 扮演， 400 条命令的风暴期间 `list` 必须照常应答；`subscribe_toggle.py` 用 `ROUND1.ready` 与 shell 会合再制造状态变化——固定 sleep 在并行跑测试时会输给脚本启动延迟，而输掉的样子和"事件流坏了"一模一样；`boom` 的第二个订阅者同理——两个 `helmsmanctl` 各按自己的节奏写文件，`events1` 有那行不等于 `events2` 已有，读一次就断言会在慢机器上假红） |
| 关机与种子（S7 / umount） | 无 | `test-shutdown`（11 例：mountinfo 的深度排序与 `/` 排除、**同路径多层保留为多条且相邻**、**同路径叠三层 → 三次 umount2、全部清空**、八进制转义解码、超过 4096 才报 ENOSPC 且不交半成品、120 个挂载照常（旧上限 64 已不成立）、垃圾行跳过、EBUSY 只对失败的那些各走一次懒卸载、已经没了的算成功、全都卸不掉时返回错误；种子两半：写回的文件正是开机搅进 urandom 的那 512 字节、长度不对时不搅也不失败） + `tests/integration/early-boot.sh`（S7 在树里没有种子时 SKIP 而不是失败） + `tools/qemu-boot.sh`（真内核，客机 `/init` 先叠三层同路径 tmpfs 再加 80 个挂载：`shutdown: 0 mounted left, 91 unmounted`、不得出现 `mounts left unknown`、种子写回、`/` 回到只读、`/dev` 走一次懒卸载；客机 `/init` 还 fork 三个单元不认识的进程（一个默认收到 SIGTERM 就走，一个忽略它，一个**收到 SIGTERM 后 fork 一个孩子再自己退出**——那孩子不在清点里，只有 cgroup 那一刀能结束它），断言 `boot S5.4: adopted 3 process(es)`（`/init` 在 scope 之前 fork 的那三个被收养进子树，否则边界规则会把它们留在外面），随后 `shutdown: ended 3 leftover process(es), 1 needed SIGKILL` 之后紧接 `shutdown: 1 swept after the list`（那个孩子是被逐个结束的，不是被整刀切的：日志里**不得**出现 `the subtree ended in one write`），并且逃逸进程在 `/dev/kmsg` 上留下的行**全部在**那句报告之前（它的行号必须小于报告那一行）——第二次启动（fsck 故意失败、S5.3/S5.4 没跑、**根本没有 cgroup**）里同一句话仍然成立，后面跟着 `no cgroup scope, the list came from /proc`，这是降级路径的真机证据）  |
| 关机收尾的残留进程 | 无（dinit 不负责它不知道的进程） | `test-leftover`（14 例，进程表注入：全部按时退出、一个忽略 SIGTERM 才被 SIGKILL 且宽限期真的等满、宽限期是预算而不是步数（250 ms 走三步而不是三百毫秒一步）、SIGKILL 也不死的被如实记进 `survived` 且不死循环、无事可做不等待、列出来时已经没了的既不发信号也不计入、`/proc` 读不了是错误而不是"没有进程"、`EPERM` 不算离开（保留在集合里、SIGKILL 再试一次、记进 `refused` 与 `survived`）、参数校验；另有真机件逐个测：`/proc` 列表里有刚 fork 的孩子而没有自己和 pid 1、换一个目录跑同一套过滤器（活孩子进、`1`/自己/非数字/带尾巴/不存在的 pid 出，路径不存在 `-ENOENT`、普通文件 `-ENOTDIR`）、活/僵尸/已收割三种判定、`kill(2)`/`pidfd_send_signal` 的 errno 换算（有 pidfd 的内核走句柄，已收割的 pid 仍是 `-ESRCH`）、等待真的等够时间。整趟 `hs_leftover_end_rest()` 不在开发机上调用——它要结束的是这台机器上的所有进程）；**cgroup 九例在 `test-scope-cgroup`、收养与所有权四例在 `test-adopt`**（同一批假件，只换了清单来源：**边界**——子树里的 101/102 被列出、被 `SIGTERM`、被结束，只在 `/proc` 里活着的 103 一次信号都没收到（`terms == 0`、`kills == 0`），`found` 是 2 不是 3，`outside` 是 1：容器运行时把它移出我们的 cgroup，就是在说"这不归你"；**收养与所有权（`test-adopt`，四例）**——S5.4 收的是整棵后代树：孩子进来，孩子的孩子也进来（迁移父进程不会带走已有的子进程，所以只认一跳是错的），僵尸（`Z`）、别人的孩子及其后代、没有 `stat` 的目录、非数字名全被挡在外面；**收窄不扩大**——`cgroup.procs` 换成一个目录（读必然失败，root 也绕不过去）时整趟返回错误、`/proc` 上的 901 一次信号都没收到；**不能离开子树**——父目录没有 `cgroup.procs` 时逐 pid 清扫照跑（903 收到 TERM 和 KILL）、`cg_killed` 为假、剩余判据落到"只剩自己"；**收养是循环**（`adopt_wave`）——表里 10 挂在 1 下、20 挂在 10 下，30 的 `ns/pid` 指向别处：一轮之后两个都在 scope 里（`found` 2、`moved` 2），30 一次都没被搬（`found` 里没有它）；把夹具里的 `cgroup.procs` 改写成"内核此刻会说的内容"再跑一遍，`found`/`moved` 都是 0——不是把同一批人再记一次；**读不到 scope 就停手**（`adopt_scope_unreadable`）——`cgroup.procs` 是目录时 `failed` 为 1、`err` 为负、`moved` 为 0，一轮就退出而不是空转；**PID namespace 归属**——`ns/pid` 指向同一个对象才留下（1、2 留，3、4 指向另一个 namespace 被丢掉）；**逃逸者**：清点时那个在宽限期里就走了、`left` 归零，而它在退出前 fork 的孩子不在第一张表里——重读子树找到它、先 `SIGTERM` 再（如需要）`SIGKILL`，`swept` 为 1，`cgroup.kill` **仍是 `0`**（没写），`cg_killed` 为假：能点名的就不整刀切；没有 `cgroup.kill` 的同一台机器照样找到并结束它（只是少了最后手段）；**最后一刀**：一个 TERM/KILL 都不死、子树一直 `populated 1` 的进程，预算花完之后才写 `cgroup.kill` 的 `1`（夹具里那次写反过来把成员清掉，于是 `cg_killed` 为真、`survived` 归零、离开 scope 后自己的 pid 在父 cgroup 里）；写了之后内核仍说 `populated 1` → `scope_populated` 为真；scope 不存在时退回 `/proc`；未打开的 scope 传给整趟是错误而不是降级）+ `tools/qemu-boot.sh`（真内核，见上一行） |
| PID 1 的最后一下（下电/重启/停机） | `systemd-shutdown` 的收尾 + `reboot(2)` | `test-final`（13 例，注入 sync/reboot/freeze：动词解析与三种拼写、**信号表**（+3/+4/+5 正常、+13/+14/+15 强制、`SIGRTMIN+0` 与 `SIGTERM`/`SIGINT` 不是我们的）、**动词到 `RB_*` 的映射**、`NONE` 不碰机器、裸机先 `sync()` 再调 syscall、容器不 `sync()`、`EPERM` 重试且在容器里收敛成"退出"、裸机彻底失败则冻结并带上原因、`ENODEV` 之类不重试、参数校验）+ `tests/integration/power.sh`（真管理器 + 控制面：`poweroff` / `halt` 的应答与 `would … (not pid 1)`；`SIGINT` 被认成 ctrl-alt-del 并要 reboot；`kill -RTMIN+14` 对一个忽略 `SIGTERM`、`TimeoutStopSec=60s` 的服务直接 SIGKILL 并立刻走完——`shutdown requested by signal: killing what is left`）+ `tools/qemu-boot.sh`（真内核：`shutdown: Powering off.` 之后必须有内核的 `reboot: Power down`，即机器真的进了 ACPI S5，而不是`helmsman` 退出去让内核 panic） |
| cgroup scope（S5.4） | 无（systemd 的 per-unit cgroup 是另一件事） | `test-scope`（8 例：目录不存在是"没有 scope"而不是错误、`cgroup.kill` 是否可用按文件是否可写判定、`cgroup.procs` 的解析（跳过自己与 pid 1、非数字行、行尾带尾巴、负数、超过首批容量的 100 条、文件不存在是 `-ENOENT`）、`cgroup.events` 的 `populated 0` 才算空（`populated 1`、缺字段、空文件、读不到都算"不空"）、离开 scope 写父目录 `cgroup.procs`、`cgroup.kill` 写 `1`、没有 `cgroup.kill` 时是 `-EOPNOTSUPP`、`create` 会建目录并把自己写进去、超长路径 `-ENAMETOOLONG`、拒绝即拒绝：父目录不存在 `-ENOENT` 而不是"没有 scope"、`create` 撞上普通文件 `-ENOENT`、`leave` 在顶层无处可去、空/超长路径的参数校验）+ `tools/qemu-boot.sh`（真内核：`boot S5.4: joined /sys/fs/cgroup/helmsman.scope (cgroup.kill available)`；关机时报告 `1 swept after the list`，即逐个结束而不是整刀切）  ；S5.3 的 `cgroup.subtree_control` 现在也在真机上断言：`tools/qemu-boot.sh` 要求 `boot S5.3: subtree control: +` 至少出现一个控制器（名单读自 `cgroup.controllers`，不硬编码——没有 `io` 的内核写 `+io` 是对不存在的文件写），而那一步的两个决定在 `test-cgroup-delegate`（9 例，不需要 cgroup2：写入是测试注入的回调）——名单变行（多行/多余空白/回车都不变成 `+`、可以接在已有前缀后面、放不下的名字整个丢掉而不是截半个）、整批一次写成功、整批被拒后逐个重试并只留下能用的（`+cpu` 被拒时结果是 `+memory +pids`，写的是四次而不是四次后缀）、全部被拒时返回 0 让调用方打 `none`、缓冲区不够时不报半个 |
| 强制关机与动作仲裁 | systemd 的 `SIGRTMIN+13/14/15` + 第一个 target 决定一切 | `tests/integration/power.sh` 四段：**重启定时器挂着时强制关机**（服务被 `kill -9`、`RestartSec=60s` 定时器已武装，`RTMIN+14` 后管理器必须在一秒级退出且日志里没有 `restarting`——评审指出的那个死循环）、**`RunStop=` 正在跑时强制关机**（`RunStop=/bin/sleep 60`，不等它）、**先普通关机再强制**（`shutdown` 之后 `TimeoutStopSec=60s` 的僵硬服务被第二刀收掉）、**先 `reboot` 再 `poweroff`**（应答仍是 `Rebooting.`、日志有 `already reboot … ignoring poweroff`、最终 `would reboot`）+ `test-final` 的 `latch` 例（首次拿走、同动词是 `SAME`、异动词是 `IGNORED` 且 `by` 不变、`NONE` 与越界值拿不走） |
| 信号入口（`SIGINT` / RT） | ctrl-alt-del → `ctrl-alt-del.target`；`SIGRTMIN+13/14/15` 立即 | 同上：`power.sh` 的 ctrl-alt-del 与立即信号两段；`test-final` 的动词映射。`SIGTERM` 走默认动作（偏离 systemd 的 reexec，理由见 DESIGN §11.5） |
| 整机状态与 `SIGHUP`（`reload`） | 无 | `test-control` 的 `status-optional-arg`（省掉单元名、多余参数仍拒绝、需要名字的动词不变）；`tests/integration/reload.sh` 末尾（`status` 无参给整机行、一个失败单元把 `running` 变成 `degraded` 且 `failed=1`、`SIGHUP` 走同一条重读路径把新文件加载进来并把删掉的卸下去） |
| 客户端中途挂断（`hangup`） | 无 | `tests/integration/hangup.sh` + `hangup.py`（五次"要 32 KiB `catlog` → 读一行 → `SO_LINGER 0` 关掉"的 RST 挂断，管理器必须还在、还要能答新客户端、日志里每个挂断各一条 warn） |
| 配置重读（`reload`） | 无 | `test-control` 的 `reload-and-catlog`（两个动词的解析、第二字段可有可无）+ `integration/reload.sh`（真管理器：新文件登记、编辑后的命令下次启动生效、运行中的只计数不改、删除即卸载、空转全零） |
| fstab 导入（S5.5） | `fstab-generator` 产出 `.mount` 单元 | `test-fstab`（10 例，纯函数：字段与注释、`\040`/`\011`/`\134` 转义、短行与相对/点号挂载点被拒、重复挂载点折叠为最后一条、`noauto`/`nofail`/`_netdev`/nfs 类型、按深度排序、选项到 `mount(2)` flag 与 data 的翻译、空参数、`hs_fstab_under` 的路径边界与五个跳过理由的先后）+ `test-sys` 的 `fstab-in-a-tree`（真管理器逻辑：`nofail` 失败后继续且父目录先建、失败的挂载点下面的条目一个目录都不建而同级的照挂、`noauto` 连目录都不建、无 `nofail` 即阶段失败、无可挂条目即 SKIP）与 `fstab-root-swap`（`/` 归 S5、swap 不挂、空 fstab 不算错）+ `integration/fstab.sh`（真进程：预置 S0–S4 进度后走到 S5.5，日志里 `/mnt/a` 先于 `/mnt/a/b`、`noauto` 目录不存在、网络挂载延后、`nofail` 失败不中断；无 `nofail` 时停在 S5.5 且 S6 未运行）|
| root 重挂载 / cgroup2 | 无对照 | `test-sys` 的 `table-shape`（顺序、以及"容器里让路的恰好是 S5–S5.5 加 S7 的种子，S6/S8 不让"和"只有 S4 替换进度文件所在文件系统"两条标志位断言）、`root-stages-skip`（`--root=` 时 S5/S5.1/S5.2/S5.3/S5.5 全部 SKIP）、`machine-verifies-readonly`（`verify` 只读，任何机器上都能跑）、`machine-prechecks-readonly`（pre 只问内核，永不返回 FATAL）、`cgroup-never-lies`（返回 0 必须 verify 通过）|
| fsck（S5.1） | `systemd-fsck` 独立单元 | `test-sys` 的 `fsck-precheck`（无 fstab、`passno 0`、树、`UUID=` 四种跳过）+ `fsck-exec-no-device`（exec 重读 fstab，找不到设备/工具时报失败而不是谎称检查过）+ `test-bootutil` 的 `child-status`（真子进程：退出码透传、exec 失败 127、被信号杀 `-EINTR`、超时 SIGKILL 后 `-ETIMEDOUT`）|
| machine-id / hostname | `systemd-machine-id-setup` | `test-sys` 的 `machine-id`（生成 32 位小写十六进制、写进 `/run`、第二次启动 SKIP、`/run` 里的 id 也算数）、`machine-id-failures`（文件被删 verify 报错、`/run` 不可写则阶段失败）、`hostname-precheck`（无文件 / 空文件 / 超长名都不动内核）|
| 覆盖率门槛 | 无 | 85%，实测 85.2%（本地，行数见每次 CI 报告） |

结论：proctests 这一项已经追平（`supervise.sh` 跑真进程）；只剩控制协议
（cptests）落后，它随 M3 的控制面一起落地。

S5–S8 的 `exec` 里"真挂载、真 remount、真改 hostname"的那几行在本机与 CI 里
都无法执行（没有 `CAP_SYS_ADMIN`，也不该让测试去动宿主机的 `/`），所以它们
不在这 85.7% 里；能测的一半（解析、排序、翻译、precheck、verify、失败路径、
超时与退出码）都测了，真机那一层（`tools/qemu-boot.sh`）另外断言"失败挂载点下面的条目被跳过"和 swap 只记 notice，
`integration/fstab.sh` 用预置进度文件绕过 S0–S4，
让 S5.5/S6/S8 在真管理器里跑一遍。

覆盖率下降是**真实的**，不是换了算法：新代码里 fork 与 exec 之间的一段无法被
gcov 统计（execve 丢掉子进程的计数器），因此在报告里显式排除并注明；其余部分
靠状态机 44 格矩阵（4 状态 × 11 事件）、`hs_cmdline_split`、`hs_file_read`、supervisor 记账单测（含
真实子进程的停止升级与重启循环）和九个真进程集成用例撑起来。

`catlog` 这一轮顺带修掉的一个真 bug：子进程原来先 `dup2()` 到捕获管道、再走 `child_redirect()`，后者对 `HS_LOG_PIPE` 打开 `/dev/null` 覆盖了管道，于是"捕获"永远为空，而单元测试看不出来——只有真 fork 一个写 stdout 的子进程才会暴露。这个顺序现在由 `test-catlog` 的 `round-trip` 钉住。

最近一轮补的是**拒绝路径**，不是数字：安装动词的超长路径、依赖表溢出、
`hs_graph_*` 的 NULL 参数、CLI 的未知选项与列表上限、控制面对不存在单元的四个
动词、`spawn` 在 exec 失败后不留僵尸。这些用例此前不存在，覆盖率的提升是它们
的副产物。

行数比下降不代表测试变薄：新增的 `src/unit/field.c` 是字段表，一行一个字段、
没有分支，测试它的是"每个字段都被加载器用到"（`helmsman-check --fields`
与 `test-load` 的 full-service 用例共同覆盖）。

---

## 换方言这一批（`Ready=` / `Gate=` / `Order=` / `Run*`）

改名不是文档工作，所以它的测试分三层，每一层钉的东西不同：

| 层 | 钉什么 | 在哪 |
|---|---|---|
| 行级改写 | 六个 `Type=` 值各自映射到一个 `Ready=` 值（`oneshot` 不许变成 `spawn`）、`After=` 保留方向、`[Mount] Type=` 一个字都不动、缓冲区不够时**拒绝而不是截断**、当前拼写原样返回 | `tests/unit/test-migrate.c`（9 例） |
| 操作员看到的样子 | 旧文件被拒且消息以 `renamed: write` 开头并点出 `--migrate`；迁移后的文件真的起得来；`Stay=yes` 的单元迁移后仍停在 `started`；`Order=after` 迁移后仍然排序（`zzz` 排在 `aaa` 前，与扫描顺序相反） | `tests/integration/migrate.sh`（`tests/meson.build` 里带第三个参数 `helmsman-check`，没有它迁移那半会 SKIP） |
| 拒绝的文案 | 旧键不是"未知键"，是"改名了"：`field.c` 末尾的 `hs_renames[]` 与 `hs_field_rename()`；`ctl load` 与 `helmsman-check` 说的是同一句 | 被上面两层覆盖；`tests/unit/test-load.c` 的 `unknown-key-suggests` 仍在钉"真正的未知键"那条路 |

变异验证 `tools/mutate-migrate.py`（CI step "Require every rename mutation to be caught"）五条，每条指名一格：
`oneshot-becomes-spawn`、`order-direction-flipped`、`mount-type-renamed`、`truncation-reports-success` 由 `test-migrate` 判，
`migrate-pointer-dropped` 由 `migrate.sh` 判——最后这条只有操作员看得见，单测看不见它。

顺带被这套测试钉住的还有 `Order=` 的新语法本身：它按行累加、方向词与名字混写、重复的 `Order=` 不是"后者生效"（与标量键相反），
`test-load` 的 `dependency-keys` 与 `test-migrate` 的 `after-becomes-order-after` 各钉一半。
