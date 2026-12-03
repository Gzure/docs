// SPDX-License-Identifier: MIT
/*
 * urma_read_qps: URMA READ 极限 QPS 压测工具（独立于 umdk 源码树编译）
 *
 * server: 注册 N 段连续内存，每段按固定 item_len 切成若干 item，等待 client 读
 * client: J 个 jetty，每个 jetty 一个发送线程 + 一个 poll 线程（或 -T single 合一），
 *         每批随机挑 B 个 item（默认 32），组成 B 个 READ WR 的链表一次 post，
 *         只在最后一个 WR 上产生 CQE（每批一个 CQE）。
 *
 * 性能相关设计：
 *   - WR 链表/SGE 预先构建，热路径只改 32 个远端地址和 tseg 指针
 *   - 随机数用 xorshift64*，下标用 mul-shift 映射，无除法
 *   - jetty / jfc 均 lock_free（一个 jetty 只有一个发送线程，一个 jfc 只有一个 poll 线程）
 *   - 每个 jetty 独立 jfc，posted/completed 计数分属不同 cache line
 *   - 每批只一个 CQE，在途批数 = jfs_depth / batch，发送端无锁背压
 *   - 线程可绑核（-C），poll 忙轮询
 *
 * 只用裸 UDMA 设备（如 udmac0d1e4），不走 bonding：设备名决定芯片/UE，
 * eid_index 决定 EID（port EID 走对应物理端口，primary EID 可走本 IODie 所有端口）。
 * 默认 RM + CTP（primary/port EID 都支持）；--rtp 可切 RTP（仅 port EID，且两端须直连）。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "urma_api.h"
#include "urma_types.h"
#include "urma_opcode.h"

#define RQ_MAGIC        0x52515053u /* "RQPS" */
#define RQ_VERSION      1
#define MAX_JETTY       256
#define MAX_SEGS        4096
#define MAX_BATCH       256
#define POLL_BATCH      64
#define CACHELINE       64
#define DEFAULT_PORT    18555
#define LAT_BUCKETS     24      /* 2^23 us ≈ 8.4s */

#define LOG(fmt, ...)  fprintf(stderr, "[rqps] " fmt "\n", ##__VA_ARGS__)
#define DIE(fmt, ...)  do { LOG("FATAL: " fmt, ##__VA_ARGS__); exit(1); } while (0)

#if defined(__aarch64__)
#define cpu_relax() __asm__ __volatile__("yield" ::: "memory")
#elif defined(__x86_64__)
#define cpu_relax() __asm__ __volatile__("pause" ::: "memory")
#else
#define cpu_relax() __asm__ __volatile__("" ::: "memory")
#endif
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

/* ------------------------------------------------------------------ */
/* 配置                                                                */
/* ------------------------------------------------------------------ */
typedef struct {
    bool is_server;
    char server_ip[128];
    uint16_t port;
    char dev_name[URMA_MAX_NAME];
    uint32_t eid_idx;
    /* server */
    uint32_t n_segs;
    uint64_t seg_size;
    uint32_t item_len;
    bool hugepage;
    bool no_fill;
    /* client */
    uint32_t jettys;
    uint32_t batch;
    uint32_t outstanding;   /* 每个 jetty 在途批数 */
    uint32_t duration;
    uint32_t warmup;
    uint32_t interval;
    bool single_thread;
    int cpus[MAX_JETTY * 2];
    int n_cpus;
    bool per_jetty;
    uint32_t verify_cnt;
    double rate_mops;       /* -R 总速率上限 (M ops/s)，0 = 不限 */
    uint32_t lat_sample;    /* 每 N 批采样一次时延，2 的幂 */
    int err_timeout;        /* jfs err_timeout，-1 用默认 */
    /* 传输 */
    urma_transport_mode_t trans_mode;
    bool use_ctp;
    int priority;           /* -1 自动 */
    bool token_plain;
    uint32_t token;
} cfg_t;

static cfg_t g_cfg = {
    .port = DEFAULT_PORT,
    .dev_name = "",
    .eid_idx = 0,
    .n_segs = 4,
    .seg_size = 64ULL << 20,
    .item_len = 64,
    .jettys = 4,
    .batch = 32,
    .outstanding = 32,
    .duration = 20,
    .warmup = 3,
    .interval = 1,
    .verify_cnt = 64,
    .lat_sample = 64,
    .err_timeout = -1,
    .trans_mode = URMA_TM_RM,
    .use_ctp = true,
    .priority = -1,
    .token = 0xACE1u,
};

static atomic_int g_stop;

/* ------------------------------------------------------------------ */
/* 带外 TCP                                                            */
/* ------------------------------------------------------------------ */
static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t jettys;
    uint32_t trans_mode;
    uint32_t use_ctp;
    uint32_t priority;      /* client 实际使用的 priority，server 跟随 */
} hello_t;

typedef struct {
    uint32_t magic;
    int32_t status;
    uint32_t n_segs;
    uint32_t item_len;
    uint64_t seg_size;
    uint32_t jettys;
    uint32_t reserved;
} hello_ack_t;

/* ------------------------------------------------------------------ */
/* URMA 公共资源                                                       */
/* ------------------------------------------------------------------ */
typedef struct {
    urma_device_t *dev;
    urma_device_attr_t attr;
    urma_context_t *ctx;
    urma_eid_t eid;
    urma_token_t token;
} dev_t_;

static dev_t_ g_dev;

static uint8_t pick_priority(int user_pri, bool use_ctp)
{
    if (user_pri >= 0) return (uint8_t)user_pri;
    union urma_tp_type_en want = {0};
    if (use_ctp) want.bs.ctp = 1; else want.bs.rtp = 1;
    for (int i = 0; i <= URMA_MAX_PRIORITY; i++) {
        if (g_dev.attr.dev_cap.priority_info[i].tp_type.value == want.value) return (uint8_t)i;
    }
    LOG("warn: no priority matches %s in dev_cap, use 0 (import 失败时请用 -P 手动指定)", use_ctp ? "CTP" : "RTP");
    return 0;
}

static void dev_init(const cfg_t *c)
{
    urma_init_attr_t ia = {0};
    if (urma_init(&ia) != URMA_SUCCESS) DIE("urma_init failed");

    if (strncmp(c->dev_name, "bonding", 7) == 0)
        LOG("warn: %s 是 bonding 设备，本工具按裸端口方式使用（不设置 bonding 模式）", c->dev_name);
    g_dev.dev = urma_get_device_by_name((char *)c->dev_name);
    if (g_dev.dev == NULL) DIE("urma_get_device_by_name(%s) failed (urma_admin show -a 查看设备)", c->dev_name);
    if (urma_query_device(g_dev.dev, &g_dev.attr) != URMA_SUCCESS) DIE("urma_query_device failed");

    /* 校验 eid_index 存在，并打印对应 EID，便于和 urma_admin show topo 对照 */
    uint32_t cnt = 0;
    urma_eid_info_t *el = urma_get_eid_list(g_dev.dev, &cnt);
    bool found = false;
    for (uint32_t i = 0; el != NULL && i < cnt; i++) {
        if (el[i].eid_index == c->eid_idx) { g_dev.eid = el[i].eid; found = true; break; }
    }
    if (el) urma_free_eid_list(el);
    if (!found) DIE("eid_index %u 不在 %s 的 EID 列表中（共 %u 个，urma_admin show -a 查看）",
                    c->eid_idx, c->dev_name, cnt);

    g_dev.ctx = urma_create_context(g_dev.dev, c->eid_idx);
    if (g_dev.ctx == NULL) DIE("urma_create_context(%s, eid %u) failed", c->dev_name, c->eid_idx);
    g_dev.token.token = c->token;

    const urma_device_cap_t *cap = &g_dev.attr.dev_cap;
    LOG("dev=%s eid_idx=%u eid=" EID_FMT " max_jfs_depth=%u max_jfc_depth=%u max_jfs_sge=%u max_read_size=%u",
        c->dev_name, c->eid_idx, EID_ARGS(g_dev.eid),
        cap->max_jfs_depth, cap->max_jfc_depth, cap->max_jfs_sge, cap->max_read_size);
}

static void dev_uninit(void)
{
    if (g_dev.ctx) (void)urma_delete_context(g_dev.ctx);
    (void)urma_uninit();
}

static void *alloc_mem(uint64_t len, bool huge)
{
    void *p = MAP_FAILED;
    if (huge) {
        p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_POPULATE, -1, 0);
        if (p == MAP_FAILED) LOG("warn: MAP_HUGETLB %lu bytes failed (%s), fallback 4K pages",
                                 (unsigned long)len, strerror(errno));
    }
    if (p == MAP_FAILED) {
        p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    }
    if (p == MAP_FAILED) DIE("mmap %lu bytes failed: %s", (unsigned long)len, strerror(errno));
    return p;
}

static urma_target_seg_t *reg_seg(void *va, uint64_t len, const cfg_t *c)
{
    urma_reg_seg_flag_t flag = {0};
    flag.bs.token_policy = c->token_plain ? URMA_TOKEN_PLAIN_TEXT : URMA_TOKEN_NONE;
    flag.bs.cacheable = URMA_NON_CACHEABLE;
    flag.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
    flag.bs.token_id_valid = URMA_TOKEN_ID_INVALID;
    urma_seg_cfg_t sc = {0};
    sc.va = (uint64_t)(uintptr_t)va;
    sc.len = len;
    sc.token_value = g_dev.token;
    sc.flag = flag;
    urma_target_seg_t *t = urma_register_seg(g_dev.ctx, &sc);
    if (t == NULL) DIE("urma_register_seg(len=%lu) failed", (unsigned long)len);
    return t;
}

/* 一组 jetty（一个共享 JFR + 每 jetty 独立发送 JFC） */
typedef struct {
    uint32_t n;
    urma_jfc_t *jfc_r;
    urma_jfr_t *jfr;
    urma_jfc_t *jfc_s[MAX_JETTY];
    urma_jetty_t *jetty[MAX_JETTY];
    urma_target_jetty_t *tjetty[MAX_JETTY];
    bool bound[MAX_JETTY];
} jetty_set_t;

static urma_jfc_t *mk_jfc(uint32_t depth)
{
    urma_jfc_cfg_t jc = {0};
    jc.depth = depth;
    jc.flag.bs.lock_free = 1;
    urma_jfc_t *jfc = urma_create_jfc(g_dev.ctx, &jc);
    if (jfc == NULL) DIE("urma_create_jfc(depth=%u) failed", depth);
    return jfc;
}

static void jetty_set_create(jetty_set_t *s, uint32_t n, uint32_t jfs_depth, uint32_t jfc_depth,
                             const cfg_t *c, urma_transport_mode_t tm, uint8_t priority)
{
    memset(s, 0, sizeof(*s));
    s->n = n;
    s->jfc_r = mk_jfc(64);

    urma_jfr_cfg_t rc = {0};
    rc.depth = 64;
    rc.flag.bs.tag_matching = URMA_NO_TAG_MATCHING;
    rc.flag.bs.token_policy = c->token_plain ? URMA_TOKEN_PLAIN_TEXT : URMA_TOKEN_NONE;
    rc.trans_mode = tm;
    rc.max_sge = 1;
    rc.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
    rc.jfc = s->jfc_r;
    rc.token_value = g_dev.token;
    s->jfr = urma_create_jfr(g_dev.ctx, &rc);
    if (s->jfr == NULL) DIE("urma_create_jfr failed");

    for (uint32_t i = 0; i < n; i++) {
        s->jfc_s[i] = mk_jfc(jfc_depth);
        urma_jetty_cfg_t jc = {0};
        jc.flag.bs.share_jfr = 1;
        jc.jfs_cfg.depth = jfs_depth;
        jc.jfs_cfg.flag.bs.lock_free = 1;
        jc.jfs_cfg.trans_mode = tm;
        jc.jfs_cfg.priority = priority;
        jc.jfs_cfg.max_sge = 1;
        jc.jfs_cfg.max_rsge = 1;
        jc.jfs_cfg.max_inline_data = 0;
        jc.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
        jc.jfs_cfg.err_timeout = c->err_timeout >= 0 ? (uint8_t)c->err_timeout : URMA_TYPICAL_ERR_TIMEOUT;
        jc.jfs_cfg.jfc = s->jfc_s[i];
        jc.shared.jfr = s->jfr;
        jc.shared.jfc = s->jfc_r;
        s->jetty[i] = urma_create_jetty(g_dev.ctx, &jc);
        if (s->jetty[i] == NULL) DIE("urma_create_jetty %u (depth=%u) failed", i, jfs_depth);
    }
}

static int jetty_import(jetty_set_t *s, uint32_t i, const urma_jetty_id_t *rid, const cfg_t *c,
                        urma_transport_mode_t tm, bool use_ctp)
{
    urma_rjetty_t rj = {0};
    rj.jetty_id = *rid;
    rj.trans_mode = tm;
    rj.type = URMA_JETTY;
    rj.tp_type = use_ctp ? URMA_CTP : URMA_RTP;
    rj.flag.bs.token_policy = c->token_plain ? URMA_TOKEN_PLAIN_TEXT : URMA_TOKEN_NONE;
    s->tjetty[i] = urma_import_jetty(g_dev.ctx, &rj, &g_dev.token);
    if (s->tjetty[i] == NULL) {
        LOG("urma_import_jetty %u failed", i);
        return -1;
    }
    if (tm == URMA_TM_RC) {
        urma_status_t st = urma_bind_jetty(s->jetty[i], s->tjetty[i]);
        if (st != URMA_SUCCESS && st != URMA_EEXIST) {
            LOG("urma_bind_jetty %u failed: %d", i, (int)st);
            (void)urma_unimport_jetty(s->tjetty[i]);
            s->tjetty[i] = NULL;
            return -1;
        }
        s->bound[i] = true;
    }
    return 0;
}

static void jetty_set_destroy(jetty_set_t *s)
{
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->bound[i]) (void)urma_unbind_jetty(s->jetty[i]);
        if (s->tjetty[i]) (void)urma_unimport_jetty(s->tjetty[i]);
    }
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->jetty[i]) (void)urma_delete_jetty(s->jetty[i]);
    }
    if (s->jfr) (void)urma_delete_jfr(s->jfr);
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->jfc_s[i]) (void)urma_delete_jfc(s->jfc_s[i]);
    }
    if (s->jfc_r) (void)urma_delete_jfc(s->jfc_r);
}

/* ------------------------------------------------------------------ */
/* Server                                                              */
/* ------------------------------------------------------------------ */
typedef struct {
    void *va[MAX_SEGS];
    urma_target_seg_t *tseg[MAX_SEGS];
} server_mem_t;

static server_mem_t g_smem;

static void server_mem_init(const cfg_t *c)
{
    uint64_t items = c->seg_size / c->item_len;
    LOG("server: %u segs x %lu bytes, item_len=%u, items/seg=%lu, total=%.2f GiB",
        c->n_segs, (unsigned long)c->seg_size, c->item_len, (unsigned long)items,
        (double)c->n_segs * (double)c->seg_size / (1024.0 * 1024 * 1024));
    for (uint32_t s = 0; s < c->n_segs; s++) {
        char *p = alloc_mem(c->seg_size, c->hugepage);
        if (!c->no_fill && c->item_len >= sizeof(uint64_t)) {
            for (uint64_t i = 0; i < items; i++) {
                uint64_t tag = ((uint64_t)s << 32) | (uint32_t)i;
                memcpy(p + i * c->item_len, &tag, sizeof(tag));
            }
        }
        g_smem.va[s] = p;
        g_smem.tseg[s] = reg_seg(p, c->seg_size, c);
    }
    LOG("server: %u segments registered", c->n_segs);
}

static void *server_session(void *arg)
{
    int fd = (int)(intptr_t)arg;
    const cfg_t *c = &g_cfg;
    hello_t h;
    hello_ack_t ack = { .magic = RQ_MAGIC };
    jetty_set_t js;
    bool created = false;

    if (recv_all(fd, &h, sizeof(h)) != 0 || h.magic != RQ_MAGIC || h.version != RQ_VERSION ||
        h.jettys == 0 || h.jettys > MAX_JETTY) {
        LOG("session: bad hello");
        ack.status = -1;
        (void)send_all(fd, &ack, sizeof(ack));
        goto out;
    }
    urma_transport_mode_t tm = (urma_transport_mode_t)h.trans_mode;
    /* 传输层与 priority 跟随 client；server 端 -P 显式指定时以 server 为准 */
    uint8_t pri = c->priority >= 0 ? (uint8_t)c->priority : pick_priority(-1, h.use_ctp != 0);
    if (c->priority < 0 && pri != (uint8_t)h.priority)
        LOG("session: warn server priority %u != client priority %u", pri, h.priority);

    /* 服务端 jetty 只作为 READ 的目标，深度给小值即可 */
    jetty_set_create(&js, h.jettys, 64, 128, c, tm, pri);
    created = true;

    ack.n_segs = c->n_segs;
    ack.item_len = c->item_len;
    ack.seg_size = c->seg_size;
    ack.jettys = h.jettys;
    if (send_all(fd, &ack, sizeof(ack)) != 0) goto out;

    urma_seg_t segs[MAX_SEGS];
    for (uint32_t i = 0; i < c->n_segs; i++) segs[i] = g_smem.tseg[i]->seg;
    urma_jetty_id_t ids[MAX_JETTY], peer_ids[MAX_JETTY];
    for (uint32_t i = 0; i < h.jettys; i++) ids[i] = js.jetty[i]->jetty_id;

    if (send_all(fd, segs, sizeof(urma_seg_t) * c->n_segs) != 0 ||
        send_all(fd, ids, sizeof(urma_jetty_id_t) * h.jettys) != 0 ||
        recv_all(fd, peer_ids, sizeof(urma_jetty_id_t) * h.jettys) != 0) {
        LOG("session: exchange failed");
        goto out;
    }

    int32_t st = 0;
    if (tm == URMA_TM_RC) { /* RC 两端都要 bind；RM 下服务端不需要导入对端 */
        for (uint32_t i = 0; i < h.jettys && st == 0; i++) {
            if (jetty_import(&js, i, &peer_ids[i], c, tm, h.use_ctp != 0) != 0) st = -1;
        }
    }
    if (send_all(fd, &st, sizeof(st)) != 0 || st != 0) goto out;
    LOG("session: client connected, %u jettys, %s+%s, priority=%u", h.jettys,
        tm == URMA_TM_RC ? "RC" : "RM", h.use_ctp ? "CTP" : "RTP", pri);

    uint32_t done;
    (void)recv_all(fd, &done, sizeof(done)); /* 阻塞直到 client 结束或断开 */
    LOG("session: client finished");
out:
    if (created) jetty_set_destroy(&js);
    close(fd);
    return NULL;
}

static int run_server(const cfg_t *c)
{
    dev_init(c);
    server_mem_init(c);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(c->port),
                                .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 64) != 0)
        DIE("listen on port %u failed: %s", c->port, strerror(errno));
    LOG("server: listening on tcp port %u (Ctrl-C to quit)", c->port);

    while (!atomic_load(&g_stop)) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        pthread_t th;
        if (pthread_create(&th, NULL, server_session, (void *)(intptr_t)fd) != 0) { close(fd); continue; }
        pthread_detach(th);
    }
    close(lfd);
    for (uint32_t s = 0; s < c->n_segs; s++) {
        (void)urma_unregister_seg(g_smem.tseg[s]);
        munmap(g_smem.va[s], c->seg_size);
    }
    dev_uninit();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Client                                                              */
/* ------------------------------------------------------------------ */
typedef struct {
    uint64_t va;
    urma_target_seg_t *tseg;
} rseg_t;

typedef struct {
    /* 只读热数据 */
    uint32_t idx;
    uint32_t batch;
    uint32_t outstanding;
    uint32_t n_segs;
    uint32_t items_per_seg;
    uint32_t item_len;
    const rseg_t *rsegs;
    urma_jetty_t *jetty;
    urma_jfc_t *jfc;
    urma_jfs_wr_t *wr;      /* batch 个 WR 组成的链表 */
    urma_sge_t *rsge;       /* batch 个远端 sge（READ: rw.src） */
    urma_sge_t *lsge;       /* batch 个本端 sge（READ: rw.dst） */
    int cpu_send;
    int cpu_poll;
    uint64_t rng;
    uint64_t lat_mask;      /* 采样掩码：seq & lat_mask == 0 的批次采样 */
    uint64_t ring_mask;
    uint64_t *t_post;       /* 采样批次的 post 时间 (ns)，按 seq & ring_mask 存放 */
    uint64_t pace_ns;       /* 限速：两批之间的最小间隔，0 = 不限 */
    /* 发送线程写 */
    _Alignas(CACHELINE) _Atomic uint64_t posted;
    _Atomic int send_done;
    /* poll 线程写 */
    _Alignas(CACHELINE) _Atomic uint64_t completed;
    _Atomic uint64_t errors;
    /* 时延直方图（poll 线程写，主线程读）：bucket k = [2^k, 2^(k+1)) us */
    _Alignas(CACHELINE) _Atomic uint64_t lat_hist[LAT_BUCKETS];
    _Atomic uint64_t lat_max_ns;
} __attribute__((aligned(CACHELINE))) jctx_t;

static inline uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static inline void lat_record(jctx_t *j, uint64_t ns)
{
    uint64_t us = ns / 1000;
    uint32_t b = us ? (uint32_t)(63 - __builtin_clzll(us)) + 1 : 0;
    if (b >= LAT_BUCKETS) b = LAT_BUCKETS - 1;
    atomic_fetch_add_explicit(&j->lat_hist[b], 1, memory_order_relaxed);
    uint64_t m = atomic_load_explicit(&j->lat_max_ns, memory_order_relaxed);
    if (ns > m) atomic_store_explicit(&j->lat_max_ns, ns, memory_order_relaxed);
}

static void *cl_alloc(size_t len)
{
    void *p = NULL;
    if (posix_memalign(&p, CACHELINE, (len + CACHELINE - 1) & ~(size_t)(CACHELINE - 1)) != 0) DIE("oom");
    memset(p, 0, len);
    return p;
}

static inline uint64_t xs64(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline uint32_t range32(uint32_t r, uint32_t n)
{
    return (uint32_t)(((uint64_t)r * n) >> 32);
}

static void bind_cpu(int cpu)
{
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0) LOG("warn: bind cpu %d failed", cpu);
}

static inline void fill_batch(jctx_t *j)
{
    const uint32_t B = j->batch, nseg = j->n_segs, nitem = j->items_per_seg, len = j->item_len;
    const rseg_t *rs = j->rsegs;
    urma_sge_t *r = j->rsge;
    uint64_t s = j->rng;
    if (nseg == 1) {
        const uint64_t base = rs[0].va;
        for (uint32_t k = 0; k < B; k++) {
            uint64_t x = xs64(&s);
            r[k].addr = base + (uint64_t)range32((uint32_t)x, nitem) * len;
        }
    } else {
        for (uint32_t k = 0; k < B; k++) {
            uint64_t x = xs64(&s);
            const rseg_t *sg = &rs[range32((uint32_t)(x >> 32), nseg)];
            r[k].addr = sg->va + (uint64_t)range32((uint32_t)x, nitem) * len;
            r[k].tseg = sg->tseg;
        }
    }
    j->rng = s;
}

/* 返回 0 成功，1 SQ 满需重试，-1 致命错误 */
static inline int post_batch(jctx_t *j)
{
    urma_jfs_wr_t *bad = NULL;
    urma_status_t st = urma_post_jetty_send_wr(j->jetty, j->wr, &bad);
    if (likely(st == URMA_SUCCESS)) return 0;
    if ((st == URMA_ENOMEM || st == URMA_EAGAIN) && bad == j->wr) return 1;
    LOG("jetty %u post failed: status=%d bad_wr=%p first=%p", j->idx, (int)st, (void *)bad, (void *)j->wr);
    return -1;
}

static inline int poll_once(jctx_t *j, uint64_t *done, urma_cr_t *cr)
{
    int n = urma_poll_jfc(j->jfc, POLL_BATCH, cr);
    if (n > 0) {
        uint64_t base = *done;
        for (int i = 0; i < n; i++) {
            if (unlikely(cr[i].status != URMA_CR_SUCCESS)) {
                atomic_fetch_add_explicit(&j->errors, 1, memory_order_relaxed);
                LOG("jetty %u CQE error status=%d local_id=%u", j->idx, (int)cr[i].status, cr[i].local_id);
            }
            uint64_t seq = base + (uint64_t)i;   /* 顺序完成，第 seq 个 CQE 对应第 seq 批 */
            if ((seq & j->lat_mask) == 0) lat_record(j, now_ns() - j->t_post[seq & j->ring_mask]);
        }
        *done += (uint64_t)n;
        atomic_store_explicit(&j->completed, *done, memory_order_release);
    } else if (n < 0) {
        atomic_fetch_add_explicit(&j->errors, 1, memory_order_relaxed);
        LOG("jetty %u urma_poll_jfc returned %d", j->idx, n);
        return -1;
    }
    return n;
}

static void *send_thread(void *arg)
{
    jctx_t *j = arg;
    bind_cpu(j->cpu_send);
    const uint64_t out = j->outstanding;
    uint64_t posted = 0, comp = 0;
    uint64_t next_ns = now_ns();

    fill_batch(j);
    while (likely(!atomic_load_explicit(&g_stop, memory_order_relaxed))) {
        if (posted - comp >= out) {
            comp = atomic_load_explicit(&j->completed, memory_order_acquire);
            if (posted - comp >= out) { cpu_relax(); continue; }
        }
        if (j->pace_ns) {
            uint64_t t = now_ns();
            if (t < next_ns) { cpu_relax(); continue; }
            next_ns = (next_ns + j->pace_ns > t + 10 * j->pace_ns) ? next_ns + j->pace_ns : t + j->pace_ns;
        }
        if ((posted & j->lat_mask) == 0) j->t_post[posted & j->ring_mask] = now_ns();
        int r = post_batch(j);
        if (unlikely(r != 0)) {
            if (r > 0) { cpu_relax(); continue; }
            atomic_fetch_add_explicit(&j->errors, 1, memory_order_relaxed);
            break;
        }
        posted++;
        atomic_store_explicit(&j->posted, posted, memory_order_release);
        fill_batch(j); /* post 返回后驱动已拷走 WQE，可立即为下一批填地址（与硬件执行重叠） */
    }
    atomic_store_explicit(&j->send_done, 1, memory_order_release);
    return NULL;
}

static void drain(jctx_t *j, uint64_t *done, urma_cr_t *cr)
{
    uint64_t posted = atomic_load_explicit(&j->posted, memory_order_acquire);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (*done < posted) {
        if (poll_once(j, done, cr) < 0) break;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (t1.tv_sec - t0.tv_sec > 3) {
            LOG("jetty %u drain timeout: posted=%lu done=%lu", j->idx, (unsigned long)posted, (unsigned long)*done);
            break;
        }
    }
}

static void *poll_thread(void *arg)
{
    jctx_t *j = arg;
    bind_cpu(j->cpu_poll);
    urma_cr_t cr[POLL_BATCH];
    uint64_t done = 0;
    while (!atomic_load_explicit(&j->send_done, memory_order_acquire)) {
        if (poll_once(j, &done, cr) < 0) break;
    }
    drain(j, &done, cr);
    return NULL;
}

/* -T single：一个线程既发又收 */
static void *single_thread(void *arg)
{
    jctx_t *j = arg;
    bind_cpu(j->cpu_send);
    urma_cr_t cr[POLL_BATCH];
    const uint64_t out = j->outstanding;
    uint64_t posted = 0, done = 0;
    uint64_t next_ns = now_ns();

    fill_batch(j);
    while (likely(!atomic_load_explicit(&g_stop, memory_order_relaxed))) {
        while (posted - done < out) {
            if (j->pace_ns) {
                uint64_t t = now_ns();
                if (t < next_ns) break;
                next_ns = (next_ns + j->pace_ns > t + 10 * j->pace_ns) ? next_ns + j->pace_ns : t + j->pace_ns;
            }
            if ((posted & j->lat_mask) == 0) j->t_post[posted & j->ring_mask] = now_ns();
            int r = post_batch(j);
            if (unlikely(r != 0)) {
                if (r > 0) break;
                atomic_fetch_add_explicit(&j->errors, 1, memory_order_relaxed);
                goto end;
            }
            posted++;
            fill_batch(j);
        }
        atomic_store_explicit(&j->posted, posted, memory_order_relaxed);
        if (poll_once(j, &done, cr) < 0) goto end;
    }
end:
    atomic_store_explicit(&j->posted, posted, memory_order_release);
    atomic_store_explicit(&j->send_done, 1, memory_order_release);
    drain(j, &done, cr);
    return NULL;
}

/* 启动前抽查：用 jetty0 读若干随机 item，核对 server 写入的 tag */
static int verify_data(jctx_t *j, const cfg_t *c, char *lbuf, urma_target_seg_t *ltseg, urma_target_jetty_t *tj)
{
    if (c->verify_cnt == 0 || j->item_len < sizeof(uint64_t)) return 0;
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    urma_cr_t cr[POLL_BATCH];
    for (uint32_t n = 0; n < c->verify_cnt; n++) {
        uint64_t x = xs64(&rng);
        uint32_t s = range32((uint32_t)(x >> 32), j->n_segs);
        uint32_t it = range32((uint32_t)x, j->items_per_seg);
        memset(lbuf, 0, sizeof(uint64_t));
        urma_sge_t rs = { .addr = j->rsegs[s].va + (uint64_t)it * j->item_len, .len = sizeof(uint64_t),
                          .tseg = j->rsegs[s].tseg };
        urma_sge_t ls = { .addr = (uint64_t)(uintptr_t)lbuf, .len = sizeof(uint64_t), .tseg = ltseg };
        urma_jfs_wr_t wr = {0};
        wr.opcode = URMA_OPC_READ;
        wr.flag.bs.complete_enable = 1;
        wr.tjetty = tj;
        wr.user_ctx = 0x7E57;
        wr.rw.src.sge = &rs; wr.rw.src.num_sge = 1;
        wr.rw.dst.sge = &ls; wr.rw.dst.num_sge = 1;
        urma_jfs_wr_t *bad = NULL;
        if (urma_post_jetty_send_wr(j->jetty, &wr, &bad) != URMA_SUCCESS) { LOG("verify: post failed"); return -1; }
        int got = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (got == 0) {
            got = urma_poll_jfc(j->jfc, POLL_BATCH, cr);
            if (got < 0) { LOG("verify: poll failed"); return -1; }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (got == 0 && t1.tv_sec - t0.tv_sec > 3) { LOG("verify: READ timeout (连通性/参数问题)"); return -1; }
        }
        if (cr[0].status != URMA_CR_SUCCESS) { LOG("verify: CQE status=%d", (int)cr[0].status); return -1; }
        uint64_t tag, want = ((uint64_t)s << 32) | it;
        memcpy(&tag, lbuf, sizeof(tag));
        if (tag != want) {
            LOG("verify: seg %u item %u mismatch: got 0x%lx want 0x%lx (server 用了 --no-fill?)",
                s, it, (unsigned long)tag, (unsigned long)want);
            return -1;
        }
    }
    LOG("verify: %u random READs OK", c->verify_cnt);
    return 0;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static uint64_t sum_completed(jctx_t *js, uint32_t n)
{
    uint64_t s = 0;
    for (uint32_t i = 0; i < n; i++) s += atomic_load_explicit(&js[i].completed, memory_order_relaxed);
    return s;
}

static int run_client(cfg_t *c)
{
    dev_init(c);
    const urma_device_cap_t *cap = &g_dev.attr.dev_cap;
    uint8_t pri = pick_priority(c->priority, c->use_ctp);

    /* 深度：在途批数 x batch，受设备上限约束 */
    uint32_t max_depth = cap->max_jfs_depth ? cap->max_jfs_depth : 4096;
    uint32_t jfs_depth = c->outstanding * c->batch;
    if (jfs_depth > max_depth) {
        c->outstanding = max_depth / c->batch;
        if (c->outstanding == 0) DIE("batch %u > max_jfs_depth %u", c->batch, max_depth);
        jfs_depth = c->outstanding * c->batch;
        LOG("warn: outstanding clamped to %u (max_jfs_depth=%u)", c->outstanding, max_depth);
    }
    /* JFC 正常每批 1 个 CQE；出错时每个 WR 都可能 flush 出 CQE，按 jfs 深度给足避免溢出 */
    uint32_t jfc_depth = jfs_depth;
    if (cap->max_jfc_depth && jfc_depth > cap->max_jfc_depth) jfc_depth = cap->max_jfc_depth;

    /* 连接 server */
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    char port[16];
    snprintf(port, sizeof(port), "%u", c->port);
    if (getaddrinfo(c->server_ip, port, &hints, &ai) != 0 || ai == NULL) DIE("resolve %s failed", c->server_ip);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) DIE("connect %s:%u failed: %s", c->server_ip, c->port, strerror(errno));
    freeaddrinfo(ai);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    hello_t h = { .magic = RQ_MAGIC, .version = RQ_VERSION, .jettys = c->jettys,
                  .trans_mode = (uint32_t)c->trans_mode, .use_ctp = c->use_ctp, .priority = pri };
    hello_ack_t ack;
    if (send_all(fd, &h, sizeof(h)) != 0 || recv_all(fd, &ack, sizeof(ack)) != 0 ||
        ack.magic != RQ_MAGIC || ack.status != 0)
        DIE("handshake failed");
    if (ack.n_segs == 0 || ack.n_segs > MAX_SEGS || ack.item_len == 0) DIE("bad server layout");

    uint64_t items64 = ack.seg_size / ack.item_len;
    if (items64 == 0 || items64 > UINT32_MAX) DIE("items per seg %lu out of range", (unsigned long)items64);
    if (cap->max_read_size && ack.item_len > cap->max_read_size)
        DIE("item_len %u > max_read_size %u", ack.item_len, cap->max_read_size);

    urma_seg_t *segs = calloc(ack.n_segs, sizeof(urma_seg_t));
    urma_jetty_id_t peer_ids[MAX_JETTY], my_ids[MAX_JETTY];
    if (recv_all(fd, segs, sizeof(urma_seg_t) * ack.n_segs) != 0 ||
        recv_all(fd, peer_ids, sizeof(urma_jetty_id_t) * c->jettys) != 0)
        DIE("recv seg/jetty info failed");

    /* 资源 */
    jetty_set_t js;
    jetty_set_create(&js, c->jettys, jfs_depth, jfc_depth, c, c->trans_mode, pri);
    for (uint32_t i = 0; i < c->jettys; i++) my_ids[i] = js.jetty[i]->jetty_id;
    if (send_all(fd, my_ids, sizeof(urma_jetty_id_t) * c->jettys) != 0) DIE("send jetty ids failed");

    for (uint32_t i = 0; i < c->jettys; i++) {
        if (jetty_import(&js, i, &peer_ids[i], c, c->trans_mode, c->use_ctp) != 0) DIE("import jetty failed");
    }
    int32_t peer_st;
    if (recv_all(fd, &peer_st, sizeof(peer_st)) != 0 || peer_st != 0) DIE("server side import/bind failed");

    urma_import_seg_flag_t isf = {0};
    isf.bs.cacheable = URMA_NON_CACHEABLE;
    isf.bs.access = URMA_ACCESS_READ | URMA_ACCESS_WRITE;
    isf.bs.mapping = URMA_SEG_NOMAP;
    rseg_t *rsegs = cl_alloc(sizeof(rseg_t) * ack.n_segs);
    urma_target_seg_t **itseg = calloc(ack.n_segs, sizeof(*itseg));
    for (uint32_t s = 0; s < ack.n_segs; s++) {
        itseg[s] = urma_import_seg(g_dev.ctx, &segs[s], &g_dev.token, 0, isf);
        if (itseg[s] == NULL) DIE("urma_import_seg %u failed", s);
        rsegs[s].va = segs[s].ubva.va;
        rsegs[s].tseg = itseg[s];
    }

    /* 本端目标缓冲：每个 jetty 一块 batch*item_len，一次注册 */
    uint64_t lper = ((uint64_t)c->batch * ack.item_len + 4095) & ~4095ULL;
    uint64_t llen = lper * c->jettys + 4096;
    char *lbuf = alloc_mem(llen, c->hugepage);
    urma_target_seg_t *ltseg = reg_seg(lbuf, llen, c);

    jctx_t *jc = cl_alloc(sizeof(jctx_t) * c->jettys);
    for (uint32_t i = 0; i < c->jettys; i++) {
        jctx_t *j = &jc[i];
        j->idx = i;
        j->batch = c->batch;
        j->outstanding = c->outstanding;
        j->n_segs = ack.n_segs;
        j->items_per_seg = (uint32_t)items64;
        j->item_len = ack.item_len;
        j->rsegs = rsegs;
        j->jetty = js.jetty[i];
        j->jfc = js.jfc_s[i];
        uint64_t ring = 1;
        while (ring < (uint64_t)c->outstanding + 1) ring <<= 1;
        j->ring_mask = ring - 1;
        j->t_post = cl_alloc(sizeof(uint64_t) * ring);
        j->lat_mask = c->lat_sample - 1;
        if (c->rate_mops > 0) {
            double batches_per_s = c->rate_mops * 1e6 / c->batch / c->jettys;
            j->pace_ns = (uint64_t)(1e9 / batches_per_s);
            if (j->pace_ns == 0) j->pace_ns = 1;
        }
        j->rng = 0x853C49E6748FEA9BULL ^ ((uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL) ^ (uint64_t)getpid();
        j->wr = cl_alloc(sizeof(urma_jfs_wr_t) * c->batch);
        j->rsge = cl_alloc(sizeof(urma_sge_t) * c->batch);
        j->lsge = cl_alloc(sizeof(urma_sge_t) * c->batch);
        char *mybuf = lbuf + lper * i;
        for (uint32_t k = 0; k < c->batch; k++) {
            j->rsge[k].len = ack.item_len;
            j->rsge[k].tseg = rsegs[0].tseg;
            j->lsge[k].addr = (uint64_t)(uintptr_t)(mybuf + (uint64_t)k * ack.item_len);
            j->lsge[k].len = ack.item_len;
            j->lsge[k].tseg = ltseg;
            urma_jfs_wr_t *w = &j->wr[k];
            w->opcode = URMA_OPC_READ;
            w->flag.bs.complete_enable = (k == c->batch - 1) ? 1 : 0; /* 每批只在尾部出一个 CQE */
            w->tjetty = js.tjetty[i];
            w->user_ctx = i;
            w->rw.src.sge = &j->rsge[k]; /* READ: src = 远端 */
            w->rw.src.num_sge = 1;
            w->rw.dst.sge = &j->lsge[k]; /* READ: dst = 本端 */
            w->rw.dst.num_sge = 1;
            w->next = (k == c->batch - 1) ? NULL : &j->wr[k + 1];
        }
        if (c->n_cpus > 0) {
            if (c->single_thread) {
                j->cpu_send = c->cpus[i % c->n_cpus];
                j->cpu_poll = -1;
            } else {
                j->cpu_send = c->cpus[(2 * i) % c->n_cpus];
                j->cpu_poll = c->cpus[(2 * i + 1) % c->n_cpus];
            }
        } else {
            j->cpu_send = j->cpu_poll = -1;
        }
    }

    if (verify_data(&jc[0], c, lbuf + lper * c->jettys, ltseg, js.tjetty[0]) != 0) DIE("data verify failed");

    LOG("client: total in-flight READ = %u (jettys %u x outstanding %u x batch %u), rate limit=%s, err_timeout=%d",
        c->jettys * c->outstanding * c->batch, c->jettys, c->outstanding, c->batch,
        c->rate_mops > 0 ? "on" : "off", c->err_timeout >= 0 ? c->err_timeout : URMA_TYPICAL_ERR_TIMEOUT);
    if (c->rate_mops > 0) LOG("client: rate limit %.2f M ops/s total", c->rate_mops);
    LOG("client: jettys=%u batch=%u outstanding=%u (jfs_depth=%u, in-flight WR/jetty=%u) mode=%s "
        "%s+%s priority=%u segs=%u items/seg=%u item_len=%u",
        c->jettys, c->batch, c->outstanding, jfs_depth, c->outstanding * c->batch,
        c->single_thread ? "single" : "split", c->trans_mode == URMA_TM_RC ? "RC" : "RM",
        c->use_ctp ? "CTP" : "RTP", pri, ack.n_segs, (uint32_t)items64, ack.item_len);

    pthread_t th_s[MAX_JETTY], th_p[MAX_JETTY];
    for (uint32_t i = 0; i < c->jettys; i++) {
        if (c->single_thread) {
            pthread_create(&th_s[i], NULL, single_thread, &jc[i]);
        } else {
            pthread_create(&th_p[i], NULL, poll_thread, &jc[i]);
            pthread_create(&th_s[i], NULL, send_thread, &jc[i]);
        }
    }

    /* 统计 */
    const double B = (double)c->batch;
    double t_start = now_s(), t_prev = t_start, t_meas = 0;
    uint64_t prev = 0, meas_base = 0;
    uint64_t *jprev = calloc(c->jettys, sizeof(uint64_t));
    bool measuring = (c->warmup == 0);
    if (measuring) t_meas = t_start;
    uint64_t prev_hist[LAT_BUCKETS] = {0};
    printf("%8s %14s %12s %10s %10s %10s %10s %8s\n", "time(s)", "READ ops/s", "batch/s", "BW(GB/s)",
           "lat_p50", "lat_p99", "lat_max", "errors");
    while (!atomic_load(&g_stop)) {
        usleep(c->interval * 1000000u);
        double t = now_s();
        uint64_t cur = sum_completed(jc, c->jettys);
        uint64_t errs = 0;
        for (uint32_t i = 0; i < c->jettys; i++) errs += atomic_load(&jc[i].errors);
        double dt = t - t_prev;
        double bps = (double)(cur - prev) / dt;
        /* 本周期批次完成时延（post -> CQE），直方图分辨率为 2 的幂 us */
        uint64_t cur_hist[LAT_BUCKETS] = {0}, tot = 0, lmax = 0;
        for (uint32_t i = 0; i < c->jettys; i++) {
            for (uint32_t b = 0; b < LAT_BUCKETS; b++)
                cur_hist[b] += atomic_load_explicit(&jc[i].lat_hist[b], memory_order_relaxed);
            uint64_t m = atomic_exchange_explicit(&jc[i].lat_max_ns, 0, memory_order_relaxed);
            if (m > lmax) lmax = m;
        }
        uint64_t dh[LAT_BUCKETS];
        for (uint32_t b = 0; b < LAT_BUCKETS; b++) { dh[b] = cur_hist[b] - prev_hist[b]; tot += dh[b]; prev_hist[b] = cur_hist[b]; }
        char p50s[16] = "-", p99s[16] = "-", maxs[16] = "-";
        if (tot) {
            uint64_t acc = 0; int got50 = 0;
            for (uint32_t b = 0; b < LAT_BUCKETS; b++) {
                acc += dh[b];
                uint64_t hi = 1ULL << b; /* 桶上界 us */
                if (!got50 && acc * 2 >= tot) { snprintf(p50s, sizeof(p50s), "<%luus", (unsigned long)hi); got50 = 1; }
                if (acc * 100 >= tot * 99) { snprintf(p99s, sizeof(p99s), "<%luus", (unsigned long)hi); break; }
            }
            if (lmax >= 1000000) snprintf(maxs, sizeof(maxs), "%.1fms", lmax / 1e6);
            else snprintf(maxs, sizeof(maxs), "%luus", (unsigned long)(lmax / 1000));
        }
        printf("%8.1f %14.0f %12.0f %10.3f %10s %10s %10s %8lu%s\n", t - t_start, bps * B, bps,
               bps * B * ack.item_len / 1e9, p50s, p99s, maxs, (unsigned long)errs, measuring ? "" : "  (warmup)");
        if (c->per_jetty) {
            for (uint32_t i = 0; i < c->jettys; i++) {
                uint64_t v = atomic_load_explicit(&jc[i].completed, memory_order_relaxed);
                printf("    jetty %3u: %12.0f ops/s\n", i, (double)(v - jprev[i]) / dt * B);
                jprev[i] = v;
            }
        }
        fflush(stdout);
        prev = cur;
        t_prev = t;
        if (errs) { LOG("errors detected, stop"); break; }
        if (!measuring && t - t_start >= c->warmup) {
            measuring = true;
            t_meas = t;
            meas_base = cur;
        }
        if (measuring && c->duration && t - t_meas >= c->duration) break;
    }
    double t_end = now_s();
    uint64_t end_cnt = sum_completed(jc, c->jettys);
    atomic_store(&g_stop, 1);

    for (uint32_t i = 0; i < c->jettys; i++) {
        pthread_join(th_s[i], NULL);
        if (!c->single_thread) pthread_join(th_p[i], NULL);
    }

    if (measuring && t_end > t_meas) {
        double ops = (double)(end_cnt - meas_base) * B / (t_end - t_meas);
        printf("\n==== summary (%.1fs, excluding %us warmup) ====\n", t_end - t_meas, c->warmup);
        printf("READ ops/s : %.3f M\n", ops / 1e6);
        printf("batch/s    : %.3f M  (batch=%u, 1 CQE/batch)\n", ops / B / 1e6, c->batch);
        printf("bandwidth  : %.3f GB/s (item_len=%u)\n", ops * ack.item_len / 1e9, ack.item_len);
        printf("per jetty  : %.3f M ops/s\n", ops / c->jettys / 1e6);
    }

    uint32_t done = 1;
    (void)send_all(fd, &done, sizeof(done));
    close(fd);

    jetty_set_destroy(&js);
    for (uint32_t s = 0; s < ack.n_segs; s++) (void)urma_unimport_seg(itseg[s]);
    (void)urma_unregister_seg(ltseg);
    munmap(lbuf, llen);
    for (uint32_t i = 0; i < c->jettys; i++) { free(jc[i].wr); free(jc[i].rsge); free(jc[i].lsge); free(jc[i].t_post); }
    free(jc); free(rsegs); free(itseg); free(segs); free(jprev);
    dev_uninit();
    return 0;
}

/* ------------------------------------------------------------------ */
/* 参数                                                                */
/* ------------------------------------------------------------------ */
static uint64_t parse_size(const char *s)
{
    char *e = NULL;
    double v = strtod(s, &e);
    switch (e && *e ? (*e | 0x20) : 0) {
        case 'k': v *= 1024; break;
        case 'm': v *= 1024 * 1024; break;
        case 'g': v *= 1024.0 * 1024 * 1024; break;
        default: break;
    }
    return (uint64_t)v;
}

static int parse_cpus(const char *s, int *out, int max)
{
    int n = 0;
    char *dup = strdup(s), *save = NULL;
    for (char *tok = strtok_r(dup, ",", &save); tok && n < max; tok = strtok_r(NULL, ",", &save)) {
        int a, b;
        if (sscanf(tok, "%d-%d", &a, &b) == 2) {
            for (int x = a; x <= b && n < max; x++) out[n++] = x;
        } else {
            out[n++] = atoi(tok);
        }
    }
    free(dup);
    return n;
}

static void usage(const char *p)
{
    fprintf(stderr,
        "URMA READ 极限 QPS 压测\n"
        "  server: %s -s [options]\n"
        "  client: %s -c <server_ip> [options]\n\n"
        "公共:\n"
        "  -d <dev>          裸 UDMA 设备名，必填，如 udmac0d1e4 (urma_admin show -a)\n"
        "  -e <eid_idx>      eid index (默认 0)；用 port EID 走指定物理端口\n"
        "  -p <port>         带外 TCP 端口 (默认 %u)\n"
        "  -m <rm|rc>        传输模式 (默认 rm)\n"
        "  --rtp             改用 RTP (默认 CTP；RTP 只能用直连端口的 port EID)，server 跟随 client\n"
        "  -P <prio>         jetty priority，默认按 dev_cap 自动匹配 CTP/RTP\n"
        "  --token-plain     seg/jfr 用 PLAIN_TEXT token (默认 NONE)\n"
        "  --hugepage        用 2M 大页分配内存 (失败自动回退)\n"
        "server:\n"
        "  -n <segs>         内存段数 (默认 4，上限 %u)\n"
        "  -S <size>         每段大小，支持 K/M/G (默认 64M)\n"
        "  -L <len>          每个 item 固定长度，即每次 READ 长度 (默认 64)\n"
        "  --no-fill         不写 item tag（client 需 -V 0）\n"
        "client:\n"
        "  -j <jettys>       jetty 数，每个 jetty 一个 send 线程 + 一个 poll 线程 (默认 4)\n"
        "  -b <batch>        每批随机 READ 数 = 每次 post 的 WR 数 (默认 32)\n"
        "  -o <outstanding>  每个 jetty 在途批数 (默认 32，jfs_depth = o*b)\n"
        "  -T <split|single> split: 发/收各一线程 (默认); single: 单线程发收\n"
        "  -C <cpulist>      绑核列表，如 4-35 或 4,6,8；split 下 jetty i 用第 2i/2i+1 个\n"
        "  -D <sec>          测试时长 (默认 20，不含预热；0=直到 Ctrl-C)\n"
        "  -w <sec>          预热 (默认 3)\n"
        "  -i <sec>          打印间隔 (默认 1)\n"
        "  -V <n>            启动前随机抽查 n 个 item 内容 (默认 64，0 关闭)\n"
        "  -v                打印每个 jetty 的 QPS\n"
        "  -R <Mops>         总速率上限 (M ops/s，均分到各 jetty)，用于找稳定上限，默认不限\n"
        "  --lat-sample <n>  每 n 批采样一次完成时延 (2 的幂，默认 64)\n"
        "  --err-timeout <n> jfs err_timeout [0,31]，超时 = 4.096us*2^n (默认 %d ≈ %.0fms)\n",
        p, p, DEFAULT_PORT, MAX_SEGS, URMA_TYPICAL_ERR_TIMEOUT,
        4.096 * (double)(1u << URMA_TYPICAL_ERR_TIMEOUT) / 1000.0);
}

enum { OPT_RTP = 1000, OPT_TOKEN, OPT_HUGE, OPT_NOFILL, OPT_LATS, OPT_ERRTO };

static void parse_args(int argc, char **argv, cfg_t *c)
{
    static struct option lo[] = {
        {"rtp", no_argument, 0, OPT_RTP},
        {"token-plain", no_argument, 0, OPT_TOKEN},
        {"hugepage", no_argument, 0, OPT_HUGE},
        {"no-fill", no_argument, 0, OPT_NOFILL},
        {"lat-sample", required_argument, 0, OPT_LATS},
        {"err-timeout", required_argument, 0, OPT_ERRTO},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    int o;
    bool role = false;
    while ((o = getopt_long(argc, argv, "sc:p:d:e:m:P:n:S:L:j:b:o:T:C:D:w:i:V:R:vh", lo, NULL)) != -1) {
        switch (o) {
            case 's': c->is_server = true; role = true; break;
            case 'c': c->is_server = false; role = true; snprintf(c->server_ip, sizeof(c->server_ip), "%s", optarg); break;
            case 'p': c->port = (uint16_t)atoi(optarg); break;
            case 'd': snprintf(c->dev_name, sizeof(c->dev_name), "%s", optarg); break;
            case 'e': c->eid_idx = (uint32_t)atoi(optarg); break;
            case 'm':
                if (strcmp(optarg, "rc") == 0) c->trans_mode = URMA_TM_RC;
                else if (strcmp(optarg, "rm") == 0) c->trans_mode = URMA_TM_RM;
                else DIE("bad -m %s", optarg);
                break;
            case 'P': c->priority = atoi(optarg); break;
            case 'n': c->n_segs = (uint32_t)atoi(optarg); break;
            case 'S': c->seg_size = parse_size(optarg); break;
            case 'L': c->item_len = (uint32_t)parse_size(optarg); break;
            case 'j': c->jettys = (uint32_t)atoi(optarg); break;
            case 'b': c->batch = (uint32_t)atoi(optarg); break;
            case 'o': c->outstanding = (uint32_t)atoi(optarg); break;
            case 'T': c->single_thread = (strcmp(optarg, "single") == 0); break;
            case 'C': c->n_cpus = parse_cpus(optarg, c->cpus, MAX_JETTY * 2); break;
            case 'D': c->duration = (uint32_t)atoi(optarg); break;
            case 'w': c->warmup = (uint32_t)atoi(optarg); break;
            case 'i': c->interval = (uint32_t)atoi(optarg); break;
            case 'V': c->verify_cnt = (uint32_t)atoi(optarg); break;
            case 'v': c->per_jetty = true; break;
            case OPT_RTP: c->use_ctp = false; break;
            case OPT_TOKEN: c->token_plain = true; break;
            case OPT_HUGE: c->hugepage = true; break;
            case OPT_NOFILL: c->no_fill = true; break;
            case 'R': c->rate_mops = atof(optarg); break;
            case OPT_LATS: c->lat_sample = (uint32_t)atoi(optarg); break;
            case OPT_ERRTO: c->err_timeout = atoi(optarg); break;
            case 'h':
            default: usage(argv[0]); exit(o == 'h' ? 0 : 1);
        }
    }
    if (!role) { usage(argv[0]); exit(1); }
    if (c->dev_name[0] == '\0') DIE("-d <dev> 必填，如 -d udmac0d1e4（urma_admin show -a 查看）");
    if (c->n_segs == 0 || c->n_segs > MAX_SEGS) DIE("-n must be 1..%u", MAX_SEGS);
    if (c->item_len == 0 || c->seg_size < c->item_len) DIE("need -S >= -L > 0");
    if (c->seg_size / c->item_len > UINT32_MAX) DIE("items per seg must < 2^32");
    if (c->jettys == 0 || c->jettys > MAX_JETTY) DIE("-j must be 1..%u", MAX_JETTY);
    if (c->batch == 0 || c->batch > MAX_BATCH) DIE("-b must be 1..%u", MAX_BATCH);
    if (c->outstanding == 0) DIE("-o must > 0");
    if (c->interval == 0) c->interval = 1;
    if (c->lat_sample == 0 || (c->lat_sample & (c->lat_sample - 1))) DIE("--lat-sample must be power of 2");
    if (c->err_timeout > 31) DIE("--err-timeout must be 0..31");
}

static void on_sig(int s)
{
    (void)s;
    atomic_store(&g_stop, 1);
}

int main(int argc, char **argv)
{
    parse_args(argc, argv, &g_cfg);
    struct sigaction sa = {0};
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return g_cfg.is_server ? run_server(&g_cfg) : run_client(&g_cfg);
}
