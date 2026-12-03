# urma_read_qps：URMA READ 极限 QPS 压测

只用裸 UDMA 设备（如 `udmac0d1e4`），不走 bonding。设备名决定芯片和 UE，`-e` 的 eid_index 决定用哪个 EID，也就是走哪个物理端口。

client 每批随机挑 32 个（`-b` 可改）固定长度的远端地址，组成 32 个 READ WR 的链表，一次 post，只在最后一个 WR 上出 CQE（每批 1 个 CQE）。每个 jetty 配一个发送线程和一个 poll 线程。

## 1. 编译（独立于 umdk 源码树）

依赖：已安装的 umdk-urma（头文件 `/usr/include/ub/umdk/urma`，库 `/usr/lib64/liburma.so`）。

```bash
cd urma_read_qps
make                      # 使用已安装的头文件和库
# 没有安装头文件、只有源码树时：
make URMA_INC="-I<umdk>/src/urma/lib/urma/core/include"
# liburma 不在 /usr/lib64：
make URMA_LIB=-L/opt/umdk/lib64
```

只有一个源文件，也可以直接编译：

```bash
gcc -O3 -mcpu=native -std=gnu11 -I/usr/include/ub/umdk/urma urma_read_qps.c -o urma_read_qps -lurma -lpthread
```

## 2. 选设备和 EID（裸端口）

```bash
urma_admin show -a      # 列出 udma 设备及全部 EID
urma_admin show topo    # 看 primary/port EID、CNA 和两端直连的端口
```

- 设备名 `udmac<X>d<Y>e<Z>`：X = 芯片，Y = IODie，Z = UE。
- 默认 **RM + CTP**，primary EID 和 port EID 都能用。
- **port EID**：只走对应的那个物理端口，测单端口极限用它。
- **primary EID**：可以走本 IODie 所有端口，能到达同一平面的所有节点。
- 如果要改用 RTP（`--rtp`），只能用 port EID，而且两端必须是**直连的那对端口**。
- 程序启动时会校验 eid_index 是否存在，并打印对应的 EID，可以和 `show topo` 对照。
- eid_index 和端口的对应关系每台机器不同，以 `urma_admin show -a` / `show topo` 为准。

## 3. 运行

**server**（被读端，先启动，常驻，可同时接多个 client 进程）：

```bash
# 8 段，每段 1GB 连续内存，每个 item 64B → 每段 16M 个 item
./urma_read_qps -s -d udmac0d1e4 -e <port_eid_idx> -n 8 -S 1G -L 64 --hugepage
```

**client**（发起 READ）：

```bash
# 16 个 jetty，每批 32 个随机 READ，每 jetty 在途 32 批（1024 WR），跑 30s
./urma_read_qps -c <server_ip> -d udmac0d1e4 -e <port_eid_idx> -j 16 -b 32 -o 32 -D 30 -C 4-35
```

默认是 RM + CTP，server 会自动跟随 client 选择的传输层和 priority。

输出示例：

```
 time(s)     READ ops/s      batch/s     BW(GB/s)     errors
     1.0       41234567      1288580        2.639          0  (warmup)
     ...
==== summary (30.0s, excluding 3s warmup) ====
READ ops/s : 48.912 M
batch/s    : 1.529 M  (batch=32, 1 CQE/batch)
bandwidth  : 3.130 GB/s (item_len=64)
per jetty  : 3.057 M ops/s
```

`READ ops/s` 就是要看的 QPS（每个 WR 一次读）。

## 4. 参数

| 参数 | 端 | 默认 | 说明 |
|---|---|---|---|
| `-s` / `-c <ip>` | | | server / client |
| `-d <dev>` | 两端 | 必填 | 裸 UDMA 设备名，如 `udmac0d1e4` |
| `-e <idx>` | 两端 | 0 | eid index，决定走哪个端口 |
| `-p <port>` | 两端 | 18555 | 带外 TCP 端口 |
| `-m rm\|rc` | client | rm | 传输模式，server 跟随 client |
| `--rtp` | client | CTP | 改用 RTP（只能用直连端口的 port EID），server 自动跟随 |
| `-P <prio>` | 两端 | 自动 | jetty priority；默认从 `dev_cap.priority_info` 找第一个匹配 CTP（或 RTP）的，server 不指定时跟随 client |
| `--token-plain` | 两端 | NONE | seg/jfr 用明文 token |
| `--hugepage` | 两端 | 关 | 2M 大页，失败自动回退 4K 页 |
| `-n <segs>` | server | 4 | 内存段数（≤4096），每段独立 mmap + 注册，段内连续 |
| `-S <size>` | server | 64M | 每段大小，支持 K/M/G |
| `-L <len>` | server | 64 | item 固定长度 = 每次 READ 的长度（≤ `max_read_size`） |
| `--no-fill` | server | 关 | 不写 item tag，省初始化时间（client 要配 `-V 0`） |
| `-j <n>` | client | 4 | jetty 数（≤256），每个 jetty 一个 send 线程 + 一个 poll 线程 |
| `-b <n>` | client | 32 | 每批 READ 数 = 每次 post 的 WR 链长度 |
| `-o <n>` | client | 32 | 每个 jetty 在途批数；`jfs_depth = o × b`，超过 `max_jfs_depth` 会自动收敛 |
| `-T split\|single` | client | split | split：发、收各一个线程；single：一个线程既发又收 |
| `-C <cpus>` | client | 不绑 | 如 `4-35` 或 `4,6,8`；split 下 jetty i 的 send 用第 2i 个、poll 用第 2i+1 个 |
| `-D <s>` | client | 20 | 测试时长（不含预热），0 = 直到 Ctrl-C |
| `-w <s>` | client | 3 | 预热时长，不计入 summary |
| `-i <s>` | client | 1 | 打印间隔 |
| `-V <n>` | client | 64 | 正式测试前随机读 n 个 item，核对 server 写的 tag（`seg<<32 \| item`），0 关闭 |
| `-v` | client | 关 | 打印每个 jetty 的 QPS |
| `-R <Mops>` | client | 不限 | 总速率上限（M ops/s，均分到各 jetty），用来找能稳定跑住的上限 |
| `--lat-sample <n>` | client | 64 | 每 n 批采样一次批完成时延（post → CQE），2 的幂 |
| `--err-timeout <n>` | client | 17 | jfs 重传超时 = 4.096us × 2^n（17 ≈ 537ms，10 ≈ 4ms） |

## 5. 实现要点（为什么这样写）

- **热路径只改地址**：每个 jetty 预先建好 32 个 WR 的链表和 SGE，每批只更新 32 个远端 `addr`（多段时还有 `tseg` 指针），然后一次 `urma_post_jetty_send_wr`，一次门铃。
- **随机数无除法**：xorshift64* 出 64 位随机数，高 32 位选段、低 32 位选 item，用 `(r * n) >> 32` 映射到区间。
- **每批 1 个 CQE**：只有最后一个 WR 带 `complete_enable`。默认是顺序完成，尾部 CQE 到达时 SQ 的 ci 已推进过整批。
- **无锁背压**：发送线程只写 `posted`，poll 线程只写 `completed`，两者在不同 cache line。`posted - completed < outstanding` 才发下一批，不会把 SQ 打满。
- **lock_free**：每个 jetty 只有一个发送线程、每个 JFC 只有一个 poll 线程，所以 jetty 和 JFC 都开了 `lock_free`。UDMA 驱动里 poll 只更新 SQ 的 ci，不拿 SQ 锁，发收分在两个线程是安全的。
- **每 jetty 独立 JFC**，poll 线程之间互不竞争。
- **本端目标缓冲固定**：每个 jetty 有一块 `b × L` 的本地缓冲，每批写回同一组槽位（压测不关心数据内容，且对 cache 更友好）。
- **裸端口**：不依赖 `urma_ubagg.h`，不设置 bonding 模式；jetty 导入用普通 `urma_rjetty_t`，`max_sge = 1`。

## 6. 冲 50M pps 的调参建议

1. **先跑基线**：用同样的设备和 eid 跑 `urma_perftest read_bw -d udmac0d1e4 -e <idx> -s 64 ...`（以你环境的 perftest 参数为准），确认单端口的硬件上限。
2. **加 jetty**：单个发送线程 post 32 个 WR 一般在亚微秒到 1µs 级，所以单 jetty 大约几百万到一两千万 ops/s。从 `-j 8` 开始往上加到 QPS 不再增长（16 / 24 / 32）。
3. **在途量**：`-o` 至少 16~64。QPS 不随 jetty 数增长但 CPU 没跑满时，加大 `-o`；`-o × -b` 要 ≤ `max_jfs_depth`。
4. **绑核**：`-C` 绑到网卡所在 IODie / NUMA 的核上，避开 0 号核和中断核。split 模式每个 jetty 占 2 个核；核不够时用 `-T single`，单线程发收往往每核效率更高，可以两种都测。
5. **多进程**：单进程到顶后，可以用多个 client 进程（`-C` 用不同核）同时连同一个 server，把各进程的 ops/s 相加。
6. **大页**：两端都加 `--hugepage`（需要先 `echo N > /proc/sys/vm/nr_hugepages`），总内存很大、地址随机分布时可以减少 UMMU/TLB miss。
7. **item 长度**：`-L 8`~`64` 测小包极限 pps。`-L` 越大越先被带宽限住（BW 列可以对照）。
8. **一个 IODie 的多个端口**：一个进程只绑一个 eid（一个端口）。想把一个 die 的所有端口一起压满，就按端口各起一组 server/client 进程（用不同的 `-e`、`-p`、`-C`），把 ops/s 相加。注意同一 IODie 上的不同 UE 共享物理端口带宽。

## 7. 吞吐先高后掉 / 多 jetty 反而更低

现象：加大负载后吞吐先冲高，然后掉到一个很低的稳定值，或者一开始就很低。这是过载崩溃：在途 READ 太多，超过了硬件某项资源的处理能力，引发丢包/NAK → 重传，重传又占用同样的处理能力，于是系统卡在低吞吐状态出不来。

先看输出里的时延列：
- **lat_max 出现几百 ms（接近 `--err-timeout` 对应的超时，默认约 537ms）**：有 WR 在等超时重传。用 `--err-timeout 10` 再测，掉速后的吞吐明显上升即可确认。
- **lat_p50 整体抬高（比如从几十 us 到几百 us），lat_max 不大**：是硬件排队或服务能力下降（比如 server 端 UMMU 页表遍历），不是超时重传。

排查实验（每次只改一个变量）：
1. 固定 `-j 6`，`-o` 取 4 / 8 / 16 / 32：找到崩溃时的总在途量（启动日志会打印 `total in-flight READ`）。
2. 固定总在途量，改 jetty 数：崩溃点只跟总在途量有关，说明是在途 READ 相关的资源上限。
3. 不限在途量，用 `-R 45 / 50 / 55` 限速：找出能稳定跑住的最高速率。
4. server 加 `--hugepage`，或者把 `-n`/`-S` 缩小（比如 1 段 64M）：崩溃消失或推后，说明是 server 端地址翻译（UMMU/TLB）。
5. 两端各在掉速前后执行 `urma_admin show_stats -d <dev> -R 8 -k 8`，对比 tx_pkt/rx_pkt 的增长速度和 *_pkt_err：包速没降但有效吞吐降了，说明在重传。同时看 `dmesg`。

## 8. 常见问题

| 现象 | 排查 |
|---|---|
| `urma_get_device_by_name` 失败 | `urma_admin show -a` 确认设备名；容器内看是否已分配 EID |
| `eid_index ... 不在 EID 列表中` | 这个 eid 不在当前命名空间，或编号写错，用 `urma_admin show -a` 查 |
| import jetty 失败 / verify 超时 | CTP 依赖 CNA 路由：`show topo` 看两端端口 CNA 是否有效且连通（CNA 为 Invalid 时不通）；用 `--rtp` 时必须是直连端口的 port EID；手动 `-P` 时两端要一致；日志里出现 "no priority matches CTP" 时用 `-P` 指定 CTP 对应的 priority |
| `CQE error status=...` | 远端访问错误一般是 token 策略不一致（两端都加或都不加 `--token-plain`）；ACK 超时是链路问题 |
| verify mismatch | server 用了 `--no-fill`，client 要加 `-V 0` |
| outstanding clamped | `-o × -b` 超过了 `max_jfs_depth`，工具会自动降低 |
