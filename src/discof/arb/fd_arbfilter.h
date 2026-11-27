#ifndef HEADER_fd_src_discof_arb_fd_arbfilter_h
#define HEADER_fd_src_discof_arb_fd_arbfilter_h

#include "../../ballet/txn/fd_txn.h"

/* fd_arbfilter 是一个共享内存对象，存放「这笔交易是否与套利相关」的
   过滤器，结构是**程序 → 指令前缀 → 账户位图**：

     - 一组关注的程序 id，每个程序挂 1..FD_ARBFILTER_PFX_PER_PROG_MAX 条
       规则：每条规则 = 一段指令前缀（指令数据的前几个字节，长度 1..8 字节
       不定长）+ 一个 u64 的账户位图（bit i 表示「这条指令的第 i 个账户」
       需要关注）；
     - 一组热池账户 key；
     - exec tile 写入的计数器。

   判定规则（fd_arbfilter_collect）：

     1. 先看指令轨迹：交易执行期间被执行过的**链上三方程序**指令（顶层指令
        与 CPI 内嵌指令；原生 builtin、precompile 与官方公共程序不进轨迹，
        见 fd_execute_instr）的程序在程序表里命中后，用该表项的规则集合去
        匹配这条指令的数据前缀；一条指令的 program 与前缀都命中，这笔交易就
        命中（PROG_PREFIX）。
     2. 程序表没命中（或者程序命中、但它的前缀一条都没匹配上）时，退回到
        热账户表：只要有一个会被提交进 bank 的账户在表里，就命中
        （HOT_ACCOUNT）。
     3. 命中后的账户列表分两种情况：

        * **program + 前缀命中**：只带出该规则位图选中的账户，按「指令的第 i
          个账户 → 交易账户表下标」解析（指令轨迹里存了这层映射）。位图不做
          提交判据过滤：只读账户、未被改动的账户照样带出来，因为配置它的人
          就是要它。
        * **热账户表命中**：带出这笔交易会被提交的全部账户（提交判据与
          fd_runtime_commit_txn 一致），这条路径没有位图。

        两种情况下账户数超过调用方给的缓冲（通知记录的 64 个槽）时都截断，
        并把 keys_trunc 置 1——记录上对应 TRUNCATED 位，读者据此降级，不会静
        默少一批账户。每条账户还带一个归属下标（属于哪条规则，热账户路径记
        FD_ARBFILTER_KEY_RULE_NONE），让读者分清多规则同时命中时账户的来路。

   两张配置表（程序表 + 前缀区、热账户表）都用开放寻址（open addressing：
   哈希冲突时沿线性探测向后找空槽）存放，单次查询是 O(1) 次探测，表本身
   常驻 L1/L2。

   过滤器由验证器之外的进程配置（见 src/app/firedancer/commands/arb/arb.c
   的 `arb` 动作），execrp / execle tile 在交易热路径上通过
   fd_arbfilter_collect 读取它。

   配置表的写入由 seqlock（序号锁：写方先用 CAS 把序号从偶数改成奇数表示
   正在写入，写完再改成偶数表示稳定）保护，写方可以在 exec tile 持续执行
   交易的同时整表替换。CAS 保证任一时刻只有一个写方，其余写方自旋等待；
   读方不加锁、不等待，只在序号显示写入尚未完成时按固定次数重试。

   匹配只读配置表：不发起系统调用、不分配内存、不打日志、不做原子读改写。
   本文件中唯一的共享内存写入是写方维护的序号。账户数据不进入本对象，这
   里只存 32 字节 key。 */

/* FD_ARBFILTER_MAGIC 标识一个已格式化的 arbfilter 内存区域。结尾的数字是
   内存布局版本：只要结构体布局发生变化（表项加字段、计数器增删等）就必须
   把版本号加一，否则新二进制 join 旧验证器的共享内存时校验会通过，而按新
   布局解读旧数据会静默错位。当前版本对应「程序表挂指令前缀、程序与账户表
   项都不再带 tag、单程序最多 64 条前缀」的布局。 */
#define FD_ARBFILTER_MAGIC (0x415242464C545235UL) /* "ARBFLTR5" */

/* FD_ARBFILTER_ALIGN 是 arbfilter 内存区域的对齐要求。 */

#define FD_ARBFILTER_ALIGN (128UL)

/* 每张表的「槽数」与「可配置条目上限」是分开的两个量：槽数固定且是 2 的
   幂（由本对象格式化时决定，之后不再改变），条目上限是调用方一次能提交的
   key 个数。条目上限不超过槽数的一半，表因此永远不会进入高装载率状态。

   装载率直接决定热路径的代价：开放寻址线性探测在装载率 α 下，未命中查询
   的期望探测次数约为 (1+1/(1-α)^2)/2，α=0.5 时约 2.5 次，α=1.0 时要扫完
   整张表。热路径上绝大多数交易是未命中，所以上限必须钉在 0.5。

   程序表 128 槽 / 64 条目，每槽 36 字节（32 字节 key + 前缀区坐标），整张
   表约 4.5 KiB；前缀区 4096 条 / 每条 24 字节，约 96 KiB；热账户表 2048
   槽 / 1024 条目，每槽 33 字节，约 66 KiB，常驻 L2。整个对象 170632 字节，
   约 166.6 KiB。 */
#define FD_ARBFILTER_PROG_SLOT_MAX  (128UL)  /* 槽数，必须是 2 的幂 */
#define FD_ARBFILTER_PROG_ENTRY_MAX (64UL)   /* 可配置的程序 id 上限 */
#define FD_ARBFILTER_ACCT_SLOT_MAX  (2048UL) /* 槽数，必须是 2 的幂 */
#define FD_ARBFILTER_ACCT_ENTRY_MAX (1024UL) /* 可配置的热账户上限 */

/* FD_ARBFILTER_PFX_SZ_MAX 是一条指令前缀的最大字节数。Solana 上的指令判别
   符不定长：Anchor 系程序用 8 字节（sha256("global:<name>") 的前 8 字节），
   dark-amm 这类程序只用 1 字节。因此前缀存的是「长度 + 实际字节」，比较时
   只比 len 个字节，不要求对齐到 8。

   FD_ARBFILTER_PFX_PER_PROG_MAX 是单个程序最多挂多少条前缀；它同时受两处约束：
   fd_arbfilter_prog_t.pfx_cnt 是 uchar（最多 255 条），而 FD_ARBFILTER_PFX_MAX
   是整个前缀区的容量（按程序条目上限铺满最坏情况算），因此任何一个合法的
   prog_set 请求都装得下。

   热路径的代价随这个上限线性变化：判定要扫完命中程序的全部前缀，因此它决定
   了单条指令最坏情况下的扫描窗口（64 条 = 1536 字节，仍在 L1 内）。 */
#define FD_ARBFILTER_PFX_SZ_MAX       (8UL)
#define FD_ARBFILTER_PFX_PER_PROG_MAX (64UL)
#define FD_ARBFILTER_PFX_MAX (FD_ARBFILTER_PFX_PER_PROG_MAX*FD_ARBFILTER_PROG_ENTRY_MAX)

/* FD_ARBFILTER_SEQ_RETRY 限制读方在撞上并发写入时重试的次数。用尽后
   查询按未命中返回，这对过滤器是安全一侧的答案（交易最多不被标记）。
   次数必须有界，以免 exec 热路径出现无界自旋。 */

#define FD_ARBFILTER_SEQ_RETRY (8UL)

/* FD_ARBFILTER_ACC_MAX 是判定时愿意扫描的账户数上界，直接取
   MAX_TX_ACCOUNT_LOCKS（ballet/txn/fd_txn.h）：账户 key 列表、三张 per-account
   掩码都按这个宽度分配，扫描超过它就等于读越界。因此它既不是策略参数，也不能
   自己调大——账户锁上限抬高时，这个上界跟着抬高，记录宽度要同批加宽（见
   fd_arbnotify.h 的断言）。

   另外两条约束限制了它能涨到多大：

     - 指令轨迹里的 program_id 是 uchar，因此合法的账户下标必须 <=255；
     - V1 交易的字节上限 4096 且取消了地址查找表，一个账户地址 32 字节，因此
       账户数最多在 128 这个量级。

   调用方若因为两侧布局不同步而给出比真实数组更大的 cnt，扫描停在这个上界，
   不会顺着坏计数读越界内存。 */

#define FD_ARBFILTER_ACC_MAX MAX_TX_ACCOUNT_LOCKS
FD_STATIC_ASSERT( MAX_TX_ACCOUNT_LOCKS<=256UL, acc_max_fits_program_id_uchar );

/* FD_ARBFILTER_BIT_* 是 fd_arbfilter_collect 返回的位。 */

#define FD_ARBFILTER_BIT_PROG_PREFIX (1UL) /* 某条指令的 program + 前缀都命中 */
#define FD_ARBFILTER_BIT_HOT_ACCOUNT (2UL) /* 热账户表命中一个会被提交的账户 */
#define FD_ARBFILTER_BIT_PFX_MISS    (4UL) /* 程序命中但前缀一条都没匹配上（只供统计） */
#define FD_ARBFILTER_BIT_BM_OOR      (8UL) /* 位图里的位超出该指令的账户数（配置错，只供统计） */

/* fd_arbfilter_pfx_t 是前缀区里的一条规则：一条指令前缀（len 个有效字节，
   其余补 0）加一个 u64 账户位图。

   bitmap 的 bit i 指「这条指令的第 i 个账户」（指令内的账户顺序，与
   fd_instr_info_t.accounts[] 一致）。同一条指令的账户布局对同一个
   program+prefix 是固定的，因此位图配一次就能长期复用；解析成账户 key 需要
   指令轨迹里那条指令的账户映射（fd_txn_instr_trace_t.acct[]）。

   u64 只能表达 bit 0..63，因此指令账户多于 64 个时，索引 64 及以后的账户无
   法被位图选中（轨迹也只存前 64 个）。len 为 0 的槽是空槽。 */

struct fd_arbfilter_pfx {
  ulong bitmap;
  uchar len;
  uchar pfx[ FD_ARBFILTER_PFX_SZ_MAX ];
};
typedef struct fd_arbfilter_pfx fd_arbfilter_pfx_t;

/* fd_arbfilter_ent 是热账户表里的一个槽：32 字节 key 与一个占用标志。 */

struct fd_arbfilter_ent {
  uchar key[ 32UL ];
  uchar used;
};
typedef struct fd_arbfilter_ent fd_arbfilter_ent_t;

/* fd_arbfilter_prog_t 是程序表里的一个槽：32 字节程序 id，加上它在前缀区
   里的起点与条数。pfx_cnt 恒 >=1：每条规则都要说清是哪条指令（前缀）、要关注
   它的哪几个账户（位图），「程序命中即发布」这种粗粒度用法已经删除。 */

struct fd_arbfilter_prog {
  uchar  key[ 32UL ];
  ushort pfx_off;
  uchar  pfx_cnt;
  uchar  used;
};
typedef struct fd_arbfilter_prog fd_arbfilter_prog_t;

/* fd_arbfilter_prog_ent_t 是 fd_arbfilter_prog_set 的输入项：一个程序 id 与
   它的一组规则（每条 = pfx_len[i] 个前缀字节 + pfx_bitmap[i] 个账户位图，
   前缀放在 pfx_data[i] 里，尾部补 0 无所谓）。调用方在栈上或堆上拼好这个数组
   提交，越界检查在写入前完成。 */

typedef struct {
  uchar key[ 32UL ];
  uchar pfx_cnt;
  uchar pfx_len   [ FD_ARBFILTER_PFX_PER_PROG_MAX ];
  uchar pfx_data  [ FD_ARBFILTER_PFX_PER_PROG_MAX ][ FD_ARBFILTER_PFX_SZ_MAX ];
  ulong pfx_bitmap[ FD_ARBFILTER_PFX_PER_PROG_MAX ]; /* bit i = 该指令的第 i 个账户 */
} fd_arbfilter_prog_ent_t;

/* fd_arbfilter_rule_t 是一条命中规则：命中的程序 id 与命中的那条指令前缀。
   按 (程序, 前缀) 去重——同一条规则在一笔交易里被两条指令调用时只留一条，
   两次调用由 fd_arbfilter_hit_t 各记一条实例。 */

typedef struct {
  uchar program[ 32UL ];
  uchar pfx_len;
  uchar pfx[ FD_ARBFILTER_PFX_SZ_MAX ];
} fd_arbfilter_rule_t;

/* fd_arbfilter_hit_t 是一次「指令实例」在共享账户表里占的那一段。

   形状照抄 Solana Message 的两层间接：CompiledInstruction{ program_id_index,
   accounts } 在这里换成 { rule_idx, idx_off / idx_len }——rule_idx 指 rules[]
   （FD_ARBFILTER_KEY_RULE_NONE 表示热账户表路径），idx_off / idx_len 给出一段
   索引表，其中每个字节是账户表（keys[]）的下标。引用顺序就是位号升序，因此按
   位号 zip 账户即可还原这条指令的账户布局。

   为什么需要它：一笔交易里同一个 program+prefix 可以被多条指令调用、各自的
   账户不同（pump_amm 一笔交易两次 swap 打两个池）。只发布账户并集的话「哪几个
   账户属于第一次调用」就丢了，消费侧只能靠「键数多于位号数」去猜，猜错就会拿
   另一个池的地址当成本次要看的池。 */

typedef struct {
  uchar rule_idx; /* 命中 rules[] 的下标，NONE=热账户表路径 */
  uchar idx_off;  /* 在索引表里的起点 */
  uchar idx_len;  /* 引用的账户条数 */
  uchar _pad;
} fd_arbfilter_hit_t;

FD_STATIC_ASSERT( sizeof(fd_arbfilter_hit_t)==4UL, arbfilter_hit_layout );

/* FD_ARBFILTER_KEY_RULE_NONE 是「这次调用不属于任何一条程序规则」的哨兵：
   它来自热账户表，或者调用方不需要归属信息。合法规则下标是
   0..FD_ARBFILTER_RULE_MAX-1。fd_arbfilter_hit_t.rule_idx 用同一个值。 */

#define FD_ARBFILTER_RULE_MAX (8UL)
#define FD_ARBFILTER_KEY_RULE_NONE (255U)

struct fd_arbfilter_shmem {
  ulong magic;

  /* seqlock 序号：偶数表示配置表稳定，奇数表示某个写方正在替换它们。
     写方用 CAS 从偶数抢占成奇数，写完再置成该偶数 +2，读方在查询结束后
     重新读取并与查询前的值比较。 */
  ulong version;

  ulong prog_mask; /* 恒为 FD_ARBFILTER_PROG_SLOT_MAX-1UL，格式化后不再改变 */
  ulong prog_cnt;  /* prog[] 中已使用的槽数 */

  fd_arbfilter_prog_t prog[ FD_ARBFILTER_PROG_SLOT_MAX ];

  ulong pfx_cnt;   /* pfx[] 中已使用的条数 */
  fd_arbfilter_pfx_t pfx[ FD_ARBFILTER_PFX_MAX ];

  ulong acct_mask; /* 恒为 FD_ARBFILTER_ACCT_SLOT_MAX-1UL，格式化后不再改变 */
  ulong acct_cnt;  /* acct[] 中已使用的槽数 */

  fd_arbfilter_ent_t acct[ FD_ARBFILTER_ACCT_SLOT_MAX ];

  /* 由 exec tile 写入，其它进程只读。这些字段是普通计数器，用 relaxed
     原子操作累加，热路径因此不需要加锁。stat_ns 目前恒为 0，保留给匹配
     耗时的累计器。

     stat_prog 按交易累加「指令的 program + 前缀命中」，stat_acct 按交易
     累加「退回热账户表并命中」，stat_skip 按交易累加两条路径都没命中的，
     三者互斥且覆盖全部交易：stat_prog + stat_acct + stat_skip == 执行过的
     交易数。stat_pfxmiss 按交易累加「程序命中但前缀一条都没匹配上」——这
     类交易会继续查热账户表，因此它既不计入 stat_prog 也不单独成一路。
     stat_published 按交易累加真正发布了记录的（命中且有会被提交的账户）,
     stat_noacct 是命中但没有任何会被提交的账户（例如失败的交易）的交易，
     因此 stat_prog + stat_acct == stat_published + stat_noacct。
     stat_traceovf 按交易累加指令轨迹溢出的笔数（超出
     FD_TXN_INSTR_TRACE_MAX 后被截断），命中判定只看已记录的指令。
     stat_trunc 按交易累加「要发布的账户装不下一条记录」的笔数（一条记录 64
     个槽），这些记录的 TRUNCATED 置位。
     stat_bm_oor 按交易累加「位图里出现了该指令没有的账户序号」的笔数：这些位
     被忽略，说明程序 + 前缀配对了、位图配错了，是最需要被运维看到的一项。 */
  ulong stat_prog;
  ulong stat_pfxmiss;
  ulong stat_acct;
  ulong stat_skip;
  ulong stat_published;
  ulong stat_noacct;
  ulong stat_traceovf;
  ulong stat_bm_oor;
  ulong stat_trunc;
  ulong stat_ns;
};

typedef struct fd_arbfilter_shmem fd_arbfilter_shmem_t;

/* arbfilter_hash 把 32 字节 key 哈希成探测起点。它对 key 的四个 64 位字
   依次做 FNV-1a 混合：足以把池子 key 打散到整张表，代价是四次装载而不是
   32 次逐字节轮。它不是密码学哈希：唯一的写方是本地受信的 `arb` 动作，
   能构造 key 的一方最多只能拉长自己账户的探测链。

   实测（test_arbfilter bench，同机同轮）：换成 fd_hash32 后平均探测格数从
   2.02 降到 1.96，但每次查询反而更慢——在这份构建里 fd_hash32 走的是「每字
   一次 fd_ulong_hash」的 fallback，多出来的乘法延迟盖过了少走的那一格。改
   哈希之前必须重新跑这个基准，不要只看混合质量。 */

FD_FN_PURE static inline ulong
arbfilter_hash( uchar const * key ) {
  ulong h = 0xcbf29ce484222325UL;
  for( ulong i=0UL; i<4UL; i++ ) {
    h ^= FD_LOAD( ulong, key + 8UL*i );
    h *= 0x100000001b3UL;
  }
  return h;
}

/* arbfilter_acct_find 在热账户表里查 key，命中返回槽号，未命中返回
   ULONG_MAX。空槽是探测链的终点，因此未命中只走完 key 所在的那条链，不会
   扫整张表（装载率上限见文件开头）。

   probe_cnt 只给单测用：传非 NULL 时累加探测次数，正式代码的两个调用点都
   传 NULL，编译器据此把计数分支整段消掉，热路径没有额外指令。

   比较用 fd_memeq：x86 上它编译成 `repe cmpsb`，有 FSRM（Fast Short REP）
   的机器上对 32 字节定长比较比展开成 4 次 64 位装载更快——微基准实测 5.54 ns
   对 7.47 ns。不要想当然地把它换成手写整数比较。

   本函数不做 FD_FN_PURE 标注：读方在 seqlock 重试循环里反复调用它，若允许
   编译器把多次调用的装载合并，重试就失去意义。调用点紧跟在 acquire 装载
   之后，acquire 保证这些装载不会被提到它前面。 */

static inline ulong
arbfilter_acct_find( fd_arbfilter_ent_t const * ent,
                     ulong                      mask,
                     uchar const *              key,
                     ulong *                    probe_cnt ) {
  ulong idx = arbfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( FD_UNLIKELY( probe_cnt ) ) (*probe_cnt)++;
    if( !ent[ idx ].used ) break;
    if( FD_UNLIKELY( fd_memeq( ent[ idx ].key, key, 32UL ) ) ) return idx;
    idx = (idx+1UL) & mask;
  }
  return ULONG_MAX;
}

/* arbfilter_prog_find 在程序表里查 key，语义与 arbfilter_acct_find 相同。
   两张表的槽布局不同（程序表项多一个前缀区坐标），因此不能共用一份探测
   代码；探测顺序、哈希与装载率上限完全一致。 */

static inline ulong
arbfilter_prog_find( fd_arbfilter_prog_t const * ent,
                     ulong                       mask,
                     uchar const *               key ) {
  ulong idx = arbfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( !ent[ idx ].used ) break;
    if( FD_UNLIKELY( fd_memeq( ent[ idx ].key, key, 32UL ) ) ) return idx;
    idx = (idx+1UL) & mask;
  }
  return ULONG_MAX;
}

/* arbfilter_pfx_match 判断一条指令（数据长度 data_len、前缀 data）是否命中
   程序表项 ent 的前缀集合。

   返回 1 表示命中，*out 指向命中的那条规则（前缀 + 账户位图）。返回 0 表示
   没有一条匹配——按「program 命中而前缀不中即视为未命中」的规则，调用方要把
   这笔交易交给热账户表兜底。pfx_cnt==0 的表项一律不匹配：prog_set 会拒绝这种
   条目（每条规则都必须说清是哪条指令、要关注哪几个账户）。

   指令数据比前缀短时不匹配：前缀是「这条指令必须以这几个字节开头」，不是
   模糊匹配。 */

static inline int
arbfilter_pfx_match( fd_arbfilter_shmem_t const *    f,
                     fd_arbfilter_prog_t const *     ent,
                     uchar const *                   data,
                     ulong                           data_len,
                     fd_arbfilter_pfx_t const **     out ) {
  ulong cnt = (ulong)ent->pfx_cnt;
  if( FD_UNLIKELY( !cnt ) ) { *out = NULL; return 0; } /* 没配规则的条目：prog_set 拒绝安装，这里一律不匹配 */

  ulong off = (ulong)ent->pfx_off;
  for( ulong i=0UL; i<cnt; i++ ) {
    fd_arbfilter_pfx_t const * pfx = &f->pfx[ off+i ];
    ulong len = (ulong)pfx->len;
    if( FD_UNLIKELY( !len || len>data_len || len>FD_ARBFILTER_PFX_SZ_MAX ) ) continue;
    /* 一个被关注的程序照样会被「没配进规则」的指令调用（PFX_MISS 这个统计就是
       为此存在），匹配与不匹配没有明确偏斜，因此不加分支提示。 */
    if( fd_memeq( pfx->pfx, data, len ) ) { *out = pfx; return 1; }
  }
  return 0;
}

/* arbfilter_rule_push 把一条命中规则（程序 + 前缀）追加到 rules[0..*cnt)，
   同一组 (program, prefix) 只留一份。容量用尽后新规则丢弃：截断只影响规则
   列表，不影响命中结论与账户列表。rules 为 NULL 时本函数不做事（纯判定）。

   返回该规则在 rules[] 中的下标：同一条规则被写入的账户用它标注归属
   （FD_ARBFILTER_KEY_RULE_NONE 表示来自热账户表）。规则列表写不进去时返回
   FD_ARBFILTER_KEY_RULE_NONE，调用方据此不给账户标规则。 */

static inline uchar
arbfilter_rule_push( fd_arbfilter_rule_t *          rules,
                     ulong *                        cnt,
                     ulong                          cap,
                     uchar const *                  program,
                     fd_arbfilter_pfx_t const *     pfx ) {
  if( FD_UNLIKELY( !rules || !cnt ) ) return FD_ARBFILTER_KEY_RULE_NONE;

  uchar len = pfx->len;
  ulong c   = *cnt;
  for( ulong i=0UL; i<c; i++ ) {
    fd_arbfilter_rule_t const * r = &rules[ i ];
    /* 重复：返回**已有那条**的下标。返回 c（= 现有条数）会给出一个越界下标，调用
       方照着写进记录后，读者只能把它当成「没有归属」——同一条规则被两条指令命中时
       就全成了 NONE。 */
    if( FD_UNLIKELY( r->pfx_len==len && fd_memeq( r->program, program, 32UL ) &&
                     fd_memeq( r->pfx, pfx->pfx, (ulong)len ) ) ) return (uchar)i;
  }
  if( FD_UNLIKELY( c>=cap ) ) return FD_ARBFILTER_KEY_RULE_NONE;

  fd_memcpy( rules[ c ].program, program, 32UL );
  rules[ c ].pfx_len = len;
  fd_memset( rules[ c ].pfx, 0, FD_ARBFILTER_PFX_SZ_MAX );
  fd_memcpy( rules[ c ].pfx, pfx->pfx, (ulong)len );
  *cnt = c+1UL;
  return (uchar)c;
}

FD_PROTOTYPES_BEGIN

/* fd_arbfilter_{align,footprint} 返回可用作 arbfilter 的内存区域所需
   的对齐与占用字节数。 */

FD_FN_CONST ulong
fd_arbfilter_align( void );

FD_FN_CONST ulong
fd_arbfilter_footprint( void );

/* fd_arbfilter_new 把一块未使用的内存区域格式化为 arbfilter：清零该
   区域，写入 magic，把序号置为 0，并初始化两张表的掩码。成功返回 shmem，
   失败返回 NULL 并打印原因。调用方不因此获得 join。 */

void *
fd_arbfilter_new( void * shmem );

/* fd_arbfilter_join 把调用方接入一块 arbfilter 内存区域，成功返回该
   对象在本进程地址空间中的指针，失败返回 NULL 并打印原因（指针为空、
   区域未对齐或 magic 不符）。 */

fd_arbfilter_shmem_t *
fd_arbfilter_join( void * shmem );

/* fd_arbfilter_prog_set 用 cnt 个程序条目重建程序表与前缀区
   （cnt<=FD_ARBFILTER_PROG_ENTRY_MAX）。每个条目带 1..PFX_PER_PROG_MAX 条
   规则，每条规则 = 1..FD_ARBFILTER_PFX_SZ_MAX 字节的指令前缀 + 一个 u64 账户
   位图。重复的程序 id 只存一份，首个出现的那组规则生效。

   下面的请求一律返回 -1 且表保持原样（越界检查全部在写入前完成）：
   条目数超限、某个程序一条规则都没有、规则条数超过单程序上限、前缀长度为 0
   或超过 FD_ARBFILTER_PFX_SZ_MAX。位图本身不做校验（任何 64 位值都合法）。

   在 exec tile 执行交易期间调用是安全的：写方之间用序号的 CAS 互斥，并发调用
   不会让表交错写入。 */

int
fd_arbfilter_prog_set( fd_arbfilter_shmem_t *              f,
                       ulong                              cnt,
                       fd_arbfilter_prog_ent_t const *     ents );

/* fd_arbfilter_acct_set 用 cnt 个 key 重建热账户表
   （cnt<=FD_ARBFILTER_ACCT_ENTRY_MAX）。重复的 key 只存一份。成功返回 0；
   cnt 越界时返回 -1，此时表保持原样。在 exec tile 执行交易期间调用是
   安全的。 */

int
fd_arbfilter_acct_set( fd_arbfilter_shmem_t * f,
                       ulong                  cnt,
                       uchar const            (*keys)[ 32UL ] );

/* fd_arbfilter_prog_idx 返回 key 在程序表中的槽号；key 不在表中，或者
   整个重试预算内都撞上并发替换时返回 ULONG_MAX。查询是 O(1) 次探测：
   与热账户表同为开放寻址，每个被检查的槽只产生一次数据装载。 */

ulong
fd_arbfilter_prog_idx( fd_arbfilter_shmem_t const * f,
                       uchar const *                key );

/* fd_arbfilter_acct_idx 返回 key 在热账户表中的槽号；key 不在表里，
   或者整个重试预算内都撞上并发替换时返回 ULONG_MAX。每个被检查的槽
   只产生一次数据装载，表常驻缓存。 */

ulong
fd_arbfilter_acct_idx( fd_arbfilter_shmem_t const * f,
                       uchar const *                key );

FD_PROTOTYPES_END

/* arbfilter_committable 判断第 i 个账户是否会被提交进 bank，判据与
   fd_runtime_commit_txn 的提交循环逐条对应：交易本身没有失败，账户可写、
   执行期被改动过，并且本笔交易持有它的 accdb 引用（bundle 里只有最后一笔
   可写交易提交同一账户）。任一掩码为 NULL 时该维度不设限，供纯判定与单测
   调用。 */

static inline int
arbfilter_committable( uchar const * writable,
                       uchar const * touched,
                       uchar const * acquired,
                       int           commit_ok,
                       ulong         i ) {
  return commit_ok &&
         ( !writable || writable[ i ] ) &&
         ( !touched  || touched [ i ] ) &&
         ( !acquired || acquired[ i ] );
}

/* arbfilter_key_take 把交易账户表下标 tx_idx 指向的 key 收进 keys[0..*cnt)，
   返回它在 keys[] 里的下标；容量用尽时置 *truncated 并返回 ULONG_MAX。

   已收过的 key 不重复追加，而是返回它**原来的位置**——索引表要指回账户表，
   共享账户（程序级配置、mint）在两条实例里必须指到同一格。emitted 是「按交易
   账户下标已收过」的 u64 位图（位图选出的账户与热账户表路径都按交易账户下标
   定位，因此同一张位图够用）；pos[] 是配套的「交易账户下标 → keys 下标」位置表
   （64 条），重复账户因此不必线性扫描。下标 >=64 时按 32 字节逐条比较定位，
   上限是 keys_cap 条。 */

/* emitted 是 64 位位图、pos 是 64 格位置表：这两个结构隐含「交易账户下标 < 64」。
   MAX_TX_ACCOUNT_LOCKS 一旦抬到 64 以上，>=64 的那批账户走不到位图，同一个账户会
   被重复收进 keys[]（不再是越界写，但「keys[] 已去重」的契约静默失效）。因此这里钉
   一条断言：要抬高账户锁上限，先把这个位图换成两个字并同步记录宽度。 */
FD_STATIC_ASSERT( MAX_TX_ACCOUNT_LOCKS<=64UL, arbfilter_emitted_bitmap_covers_accounts );

static inline ulong
arbfilter_key_take( uchar      (* keys)[ 32UL ],
                    ulong *      cnt,
                    ulong        cap,
                    int *        truncated,
                    uchar const * accs,
                    ulong        tx_idx,
                    ulong *      emitted,
                    uchar *      pos ) {
  uchar const * key = accs + tx_idx*32UL;

  if( FD_LIKELY( tx_idx<64UL ) ) {
    ulong mask = 1UL<<tx_idx;
    /* pos[] 记「交易账户下标 → keys 下标」，重复账户因此是 O(1) 的：共享的程序
       级账户在两条指令的实例里都会被引用，这条分支在真实交易里天天走。 */
    if( FD_UNLIKELY( *emitted & mask ) ) return (ulong)pos[ tx_idx ];
    if( FD_UNLIKELY( *cnt>=cap ) ) { if( truncated ) *truncated = 1; return ULONG_MAX; }
    fd_memcpy( keys[ *cnt ], key, 32UL );
    pos[ tx_idx ] = (uchar)( *cnt );
    *emitted |= mask;
    return ( *cnt )++;
  }

  /* 下标 >=64（账户锁上限抬高后的路径）：没有位置表可用，按 32 字节逐条定位。 */
  for( ulong i=0UL; i<*cnt; i++ ) if( FD_UNLIKELY( fd_memeq( keys[ i ], key, 32UL ) ) ) return i;
  if( FD_UNLIKELY( *cnt>=cap ) ) { if( truncated ) *truncated = 1; return ULONG_MAX; }
  fd_memcpy( keys[ *cnt ], key, 32UL );
  return ( *cnt )++;
}

/* arbfilter_hit_open 在实例表里开一条实例并返回它的下标，返回 ULONG_MAX 表示
   实例表装不下（已置截断）。 */

static inline ulong
arbfilter_hit_open( fd_arbfilter_hit_t * hits,
                    ulong *              hit_n,
                    ulong                hits_cap,
                    int *                truncated,
                    uchar                rule_idx ) {
  if( FD_UNLIKELY( *hit_n>=hits_cap ) ) { if( truncated ) *truncated = 1; return ULONG_MAX; }
  fd_arbfilter_hit_t * hit = &hits[ *hit_n ];
  hit->rule_idx = rule_idx;
  hit->idx_off  = 0U;
  hit->idx_len  = 0U;
  hit->_pad     = 0U;
  return ( *hit_n )++;
}

/* arbfilter_index_push 把账户表下标追加进索引表；装不下时置截断并跳过。 */

static inline void
arbfilter_index_push( uchar * indices,
                      ulong * idx_n,
                      ulong   idx_cap,
                      int *   truncated,
                      ulong   key_idx ) {
  if( FD_UNLIKELY( *idx_n>=idx_cap ) ) { if( truncated ) *truncated = 1; return; }
  indices[ ( *idx_n )++ ] = (uchar)key_idx;
}

/* arbfilter_hit_close 收尾一条实例：记下它在索引表里占的那一段。 */

static inline void
arbfilter_hit_close( fd_arbfilter_hit_t * hits,
                     ulong                hit_at,
                     ulong                idx_off,
                     ulong                idx_n,
                     int *                truncated ) {
  /* idx_off / idx_len 是 uchar：调用方给 idx_cap > 256 时段起点会回绕成错段，
     因此这里按 255 截断并置位，不写一个读者会误解的段。 */
  ulong off = fd_ulong_min( idx_off,        255UL );
  ulong len = fd_ulong_min( idx_n-idx_off,  255UL );
  if( FD_UNLIKELY( off!=idx_off || len!=idx_n-idx_off ) ) { if( truncated ) *truncated = 1; }
  hits[ hit_at ].idx_off = (uchar)off;
  hits[ hit_at ].idx_len = (uchar)len;
}

/* fd_arbfilter_collect 用过滤器判定一笔已经执行完的交易，返回
   FD_ARBFILTER_BIT_* 的位掩码，并按调用方的缓冲带走两样东西：

     - rules / rule_cnt：命中的「程序 + 指令前缀」，按判定顺序去重，最多
       rules_cap 条。热账户表命中的交易没有程序与前缀，rules 为空。命中超过
       rules_cap 组时，多出来的规则不记录，它们选中的账户仍进 keys（归属标
       NONE），并置 keys_trunc=1。
     - keys / key_cnt：要发布去重的账户表，最多 keys_cap 条，按发现顺序去重。口径
       分两条路径：

         * program + 前缀命中：只收该规则 u64 位图选中的账户——bit i 指「这条
           指令的第 i 个账户」，经轨迹里的 acct[] 映射成交易账户表下标。这条
           路径不做提交判据过滤（只读、未被改动的账户照样带出来，因为配它的人
           就是要它）。
         * 热账户表命中：收这笔交易**所有会被提交进 bank 的账户**，判据与
           arbfilter_committable 一致（提交阶段真正会写进账户库的那一批）。


       两条路径都可能装不下 keys_cap 条：截断并置 keys_trunc，不静默丢。

     - indices / idx_cnt / hits / hit_cnt：**指令实例**。每命中一条指令就开一条
       实例（hits[hit]：命中哪条规则 + 在索引表里占的哪一段），这条指令按位图
       选中的账户依次写进 indices[…]（每个字节是 keys[] 的下标）。同一条规则被两
       条指令命中就是两条实例，各自带自己的账户；共享账户在 keys[] 里只占一格，
       两条实例都指回它。热账户表路径只有一条实例，rule_idx 为 NONE，引用全部会
       被提交的账户。只给 keys 时账户照收但不记录实例（keys 与 indices+hits 是两
       个独立开关：没有 indices+hits 就没有分组信息，对应计数保持 0）。四条计数
       任一装不下都置截断。

   判定分两段，顺序即短路顺序：

     1. 指令轨迹（PROG_PREFIX）。trace 里的每一条记录对应一条执行过的指令
        （顶层指令与 CPI 内嵌指令），**只有链上三方程序的指令**——原生
        builtin（system、compute budget、vote、stake、loader、zk-elgamal）、
        precompile（ed25519、secp256k1）与官方公共程序（token、token-2022、
        ATA、memo v1/v3）都不进轨迹，配置侧也不接受它们。
        program_id 是交易账户表下标，因此程序
        key 直接从 accs 取，不必解析交易字节。程序在程序表里命中后，用该表
        项的规则集合匹配指令数据前缀（arbfilter_pfx_match），命中规则再用它
        的 u64 位图挑账户。一条指令命中即置位，但循环不提前退出：一笔多跳
        交易可能同时命中多组 (程序, 前缀)，规则列表与账户列表（各规则位图的
        并集）都要完整。
     2. 热账户表（HOT_ACCOUNT）。第 1 段没有命中任何规则时才执行：只在「会
        被提交」的账户里探测，命中一个即置位并停止。程序命中而前缀全不中
        的交易也走这一段（见 FD_ARBFILTER_BIT_PFX_MISS），这是「程序过滤先
        行、账户表兜底」的直接结果：只改动池账户余额、完全不涉及关注程序的
        交易（例如用 system 程序给池子账户转 SOL）照样能被抓到。

   热路径代价：绝大多数交易在第 1 段就结束（每条指令一次哈希探测），第 2
   段对 1~3 个会被提交的账户各做一次哈希探测。

   trace 为 NULL 或 trace_cnt 为 0 时第 1 段整体跳过（纯账户表判定，单测
   与只需要「是否相关」的调用点用）。trace_ovf 为 1 表示抓取时超出了容量、
   有指令没被检查：判定继续，溢出笔数由调用方累加 stat_traceovf。

   accs 是该交易已解析的账户 key 列表，按 32 字节步长紧密排列，acc_cnt 是
   其长度；超过 FD_ARBFILTER_ACC_MAX 的部分不扫描（见该常量的说明）。用字节指针而不是 fd_acct_addr_t 指针，是为了让调用方能直接传入
   fd_pubkey_t 数组而无需强制类型转换（那会触犯严格别名规则）。

   writable / touched / acquired 是 fd_txn_out_t.accounts 里同名 per-account
   标志（is_writable / touched / account_acquired），commit_ok 表示这笔交易
   会提交。任一掩码为 NULL 时该维度不设限，供纯判定与单测使用。

   本函数运行在 exec 热路径上：不发起系统调用、不分配内存、不打日志、不加
   锁、不写共享内存。 */

static inline ulong
fd_arbfilter_collect( fd_arbfilter_shmem_t const *  filter,
                      uchar const *                 accs,
                      ulong                         acc_cnt,
                      uchar const *                 writable,
                      uchar const *                 touched,
                      uchar const *                 acquired,
                      int                           commit_ok,
                      void const *                  trace,      /* fd_txn_instr_trace_t const * */
                      ulong                         trace_cnt,
                      int                           trace_ovf,
                      fd_arbfilter_rule_t *         rules,
                      ulong *                       rule_cnt,
                      ulong                         rules_cap,
                      uchar                      (* keys)[ 32UL ],
                      ulong *                       key_cnt,
                      ulong                         keys_cap,
                      uchar *                       indices,    /* keys_cap 上限内的下标表 */
                      ulong *                       idx_cnt,
                      ulong                         idx_cap,
                      fd_arbfilter_hit_t *          hits,
                      ulong *                       hit_cnt,
                      ulong                         hits_cap,
                      int *                         keys_trunc ) {
  (void)trace_ovf; /* 判定不受溢出影响，只有统计用到它 */

  ulong bits = 0UL;
  if( FD_LIKELY( rule_cnt  ) ) *rule_cnt   = 0UL;
  if( FD_LIKELY( key_cnt   ) ) *key_cnt    = 0UL;
  if( FD_LIKELY( idx_cnt   ) ) *idx_cnt    = 0UL;
  if( FD_LIKELY( hit_cnt   ) ) *hit_cnt    = 0UL;
  if( FD_LIKELY( keys_trunc) ) *keys_trunc = 0;

  /* 账户数上界见 FD_ARBFILTER_ACC_MAX：本函数从不假设 acc_cnt 一定落在调用
     方数组的容量之内，超出就给一个确定的截断结论，而不是顺着坏计数读内存。 */
  acc_cnt = fd_ulong_min( acc_cnt, FD_ARBFILTER_ACC_MAX );

  ulong key_n     = 0UL;   /* keys[] 中的有效条数 */
  ulong idx_n     = 0UL;   /* indices[] 中的有效条数 */
  ulong hit_n     = 0UL;   /* hits[] 中的有效条数 */
  int   truncated = 0;
  ulong emitted   = 0UL;   /* 已收过的交易账户下标位图 */
  uchar pos[ 64UL ];       /* 交易账户下标 → keys 下标，重复账户 O(1) 定位 */
  fd_memset( pos, 0, sizeof(pos) );

  /* 收集账户只看 keys；实例与索引表可以不给（只关心账户并集、不关心分组的调用
     方）。给了 indices+hits 才会把每条命中指令的账户段记下来——只给 keys 表达不
     出「哪几个账户属于哪次调用」。 */
  int const collect  = !!keys;
  int const grouping = !!( indices && hits );

  /* 第一段：指令轨迹，program + 指令前缀，命中后按该规则的位图收账户。 */
  fd_txn_instr_trace_t const * tr = (fd_txn_instr_trace_t const *)trace;
  for( ulong i=0UL; i<trace_cnt; i++ ) {
    fd_txn_instr_trace_t const * rec = &tr[ i ];
    ulong prog_idx = (ulong)rec->program_id;
    if( FD_UNLIKELY( prog_idx>=acc_cnt ) ) continue;             /* 交易数据不一致 */
    if( FD_UNLIKELY( (ulong)rec->data_len>FD_TXN_INSTR_TRACE_DATA_MAX ) ) continue;

    uchar const * key  = accs + prog_idx*32UL;
    ulong         slot = fd_arbfilter_prog_idx( filter, key );
    /* 轨迹里有交易碰到的每一个三方程序，而程序表只关注其中几个，因此「不在表
       里」是常态（这条也是绝大多数交易在这里就结束的原因）。 */
    if( FD_LIKELY( slot==ULONG_MAX ) ) continue;

    fd_arbfilter_pfx_t const * pfx;
    /* 同一段说明见 arbfilter_pfx_match：被关注的程序也会被没配进规则的指令
       调用，匹配与否没有明确偏斜。 */
    if( !arbfilter_pfx_match( filter, &filter->prog[ slot ], rec->data, (ulong)rec->data_len, &pfx ) ) {
      /* 程序命中但前缀不中：这笔交易不算命中（除非热账户表兜底），但要让调用
         方知道它是因为前缀错了才落到账户表的（配错的判别符会在这里现形）。 */
      bits |= FD_ARBFILTER_BIT_PFX_MISS;
      continue;
    }

    bits |= FD_ARBFILTER_BIT_PROG_PREFIX;
    uchar rule_idx = arbfilter_rule_push( rules, rule_cnt, rules_cap, key, pfx );
    /* 规则列表装不下（一笔交易命中超过 rules_cap 组 (程序, 前缀)）：这条规则
       选中的账户照样收进 keys（不让数据缺失），但归属只能标 NONE，因此必须置
       截断位，免得读者把「归属为空」误当成「来自热账户表」。重复命中同一条
       规则会返回它的下标，不落到这里。 */
    if( FD_UNLIKELY( rules && rule_idx==FD_ARBFILTER_KEY_RULE_NONE ) ) truncated = 1;

    /* 只判定不收集的调用（keys 为空）跳过收集段，因此 BM_OOR 只在收集路径上
       出现。 */
    if( FD_UNLIKELY( !collect ) ) continue;

    /* 这条指令就是**一次实例**：先开一条实例，再把它选中的账户依次写进索引表，
       最后记下这一段。同一条规则被两条指令命中因此是两条实例，各自带自己的
       账户——这正是平铺账户表表达不了的那一层。 */
    ulong hit_at  = grouping ? arbfilter_hit_open( hits, &hit_n, hits_cap, &truncated, rule_idx )
                             : ULONG_MAX;
    ulong idx_off = idx_n;

    /* 按位图收账户：bit i = 这条指令的第 i 个账户。位号超出该指令的账户数说明
       位图配错了（多配的位被忽略，可观测），交易账户下标越界则说明轨迹与账户
       表不同步，同样跳过。 */
    ulong bitmap = pfx->bitmap;
    ulong n      = (ulong)rec->acct_cnt;
    if( FD_UNLIKELY( n>(ulong)FD_TXN_INSTR_TRACE_ACCT_MAX ) ) n = (ulong)FD_TXN_INSTR_TRACE_ACCT_MAX;
    for( ulong b=0UL; bitmap; b++, bitmap>>=1 ) {
      if( FD_LIKELY( !( bitmap & 1UL ) ) ) continue;
      if( FD_UNLIKELY( b>=n ) ) { bits |= FD_ARBFILTER_BIT_BM_OOR; continue; }
      ulong tx_idx = (ulong)rec->acct[ b ];
      if( FD_UNLIKELY( tx_idx>=acc_cnt ) ) continue;
      ulong key_idx = arbfilter_key_take( keys, &key_n, keys_cap, &truncated, accs, tx_idx, &emitted, pos );
      if( FD_UNLIKELY( key_idx==ULONG_MAX ) ) continue;          /* 账户表满 */
      if( FD_LIKELY( grouping ) ) arbfilter_index_push( indices, &idx_n, idx_cap, &truncated, key_idx );
    }

    if( FD_LIKELY( hit_at!=ULONG_MAX ) ) arbfilter_hit_close( hits, hit_at, idx_off, idx_n, &truncated );
  }

  /* 第二段：热账户表，只在第 1 段没有任何命中时探测；命中后带出这笔交易会被
     提交的全部账户（这条路径没有位图）。

     这一段的执行频率很高：关注的程序只有几个，绝大部分交易根本不会调用它们，
     因此「第 1 段没命中」是常态，这段探测就是绝大多数交易要走的落空路径。 */
  if( FD_LIKELY( !( bits & FD_ARBFILTER_BIT_PROG_PREFIX ) ) ) {
    /* 先判定：只在会被提交的账户里探测，命中一个就停。 */
    int hit = 0;
    for( ulong i=0UL; i<acc_cnt; i++ ) {
      /* 一笔交易里会被提交的账户只是少数（只读、没被改动的都不算），热账户更
         是这几个里的少数，所以两个「跳过」都是常见路径。 */
      if( FD_LIKELY( !arbfilter_committable( writable, touched, acquired, commit_ok, i ) ) ) continue;
      if( FD_LIKELY( fd_arbfilter_acct_idx( filter, accs + i*32UL )==ULONG_MAX ) ) continue;
      hit = 1;
      break;
    }

    if( FD_UNLIKELY( hit ) ) {
      bits |= FD_ARBFILTER_BIT_HOT_ACCOUNT;

      /* 再收集：命中后带出所有会被提交的账户，与命中的是哪一个无关（这几个账
         户是同一个 slab 上的状态，下游要一起读）。这条路径只有一条实例，规则
         归属为 NONE。 */
      if( FD_LIKELY( collect ) ) {
        ulong hit_at  = grouping ? arbfilter_hit_open( hits, &hit_n, hits_cap, &truncated,
                                                      (uchar)FD_ARBFILTER_KEY_RULE_NONE )
                                 : ULONG_MAX;
        ulong idx_off = idx_n;
        for( ulong i=0UL; i<acc_cnt; i++ ) {
          if( FD_LIKELY( !arbfilter_committable( writable, touched, acquired, commit_ok, i ) ) ) continue;
          ulong key_idx = arbfilter_key_take( keys, &key_n, keys_cap, &truncated, accs, i, &emitted, pos );
          if( FD_UNLIKELY( key_idx==ULONG_MAX ) ) continue;      /* 账户表满 */
          if( FD_LIKELY( grouping ) ) arbfilter_index_push( indices, &idx_n, idx_cap, &truncated, key_idx );
        }
        if( FD_LIKELY( hit_at!=ULONG_MAX ) ) arbfilter_hit_close( hits, hit_at, idx_off, idx_n, &truncated );
      }
    }
  }

  if( FD_LIKELY( key_cnt    ) ) *key_cnt    = key_n;
  if( FD_LIKELY( idx_cnt    ) ) *idx_cnt    = idx_n;
  if( FD_LIKELY( hit_cnt    ) ) *hit_cnt    = hit_n;
  if( FD_LIKELY( keys_trunc ) ) *keys_trunc = truncated;
  return bits;
}

/* fd_arbfilter_match 只给出判定结果：它是 fd_arbfilter_collect 不带任何缓冲
   的薄封装，命中规则与返回值逐位相同，供只需要「是否相关」的调用点使用。
   本函数同样不发起系统调用、不分配内存、不打日志、不加锁、不写共享内存。 */

static inline ulong
fd_arbfilter_match( fd_arbfilter_shmem_t const * f,
                    uchar const *                accs,
                    ulong                        acc_cnt,
                    void const *                 trace,
                    ulong                        trace_cnt ) {
  return fd_arbfilter_collect( f, accs, acc_cnt,
                               NULL, NULL, NULL, 1,
                               trace, trace_cnt, 0,
                               NULL, NULL, 0UL,
                               NULL, NULL, 0UL,
                               NULL, NULL, 0UL,
                               NULL, NULL, 0UL,
                               NULL );
}

#endif /* HEADER_fd_src_discof_arb_fd_arbfilter_h */
