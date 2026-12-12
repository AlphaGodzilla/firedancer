#ifndef HEADER_fd_src_discof_arb_fd_arbfilter_h
#define HEADER_fd_src_discof_arb_fd_arbfilter_h

#include "../../ballet/txn/fd_txn.h"

/* fd_arbfilter 是一个共享内存对象，存放「这条指令是否命中」的过滤器，结构是
   **程序 → 指令前缀 → 三个位号**：

     - 一组关注的程序 id，每个程序挂 1..FD_ARBFILTER_PFX_PER_PROG_MAX 条规则；
     - 每条规则 = 一段指令前缀（指令数据的前几个字节，长度 1..8 字节不定长）+
       池与两个 mint 在该指令账户表里的位号；
     - exec tile 写入的四个计数器。

   判定在每条指令执行成功后做（见 fd_execute_instr）：先按指令的程序探测程序
   表，命中后顺序扫该程序的规则区比较前缀；命中一条就按规则的三个位号从这条
   指令的账户表里取出池与两个 mint 的地址，作为一条三元组累积到这笔交易的命中
   缓冲。程序表里只有链上三方程序（配置侧就拒绝原生程序与公共程序），因此执行
   路径上不需要 owner / precompile / 公共程序这三类判定：它们只是「程序表探测
   未命中」，一次哈希探测即结束。

   位号是**该指令账户表里的第几位**（IDL 的账户顺序），不是交易账户表下标：同
   一个池在不同交易里落在交易账户表第几位各不相同，配置方既不需要也无法预先
   指定那个数。三个位号必填，只订阅同时带池与两个 mint 的指令。

   程序表用开放寻址（哈希冲突时沿线性探测向后找空槽）存放；规则区是该程序自
   己的一段连续条目，扫描窗口就是它自己的 pfx_cnt。配置表的写入由 seqlock
   （序号锁：写方先用 CAS 把序号从偶数改成奇数表示正在写入，写完再改成偶数表
   示稳定）保护，写方可以在 exec tile 持续执行交易的同时整表替换。

   匹配只读配置表：不发起系统调用、不分配内存、不打日志、不做原子读改写。本
   对象唯一的共享内存写入是写方维护的序号与 exec tile 的计数器。账户数据不进
   入本对象，这里只存 32 字节的程序 key 与位号。 */

/* FD_ARBFILTER_MAGIC 标识一个已格式化的 arbfilter 内存区域。结尾的数字是
   内存布局版本：结构体布局发生变化（规则叶子换成三个位号、热账户表删除）就必
   须把版本号加一，否则新二进制 join 旧验证器的共享内存时校验会通过，而按新布
   局解读旧数据会静默错位。 */
#define FD_ARBFILTER_MAGIC (0x415242464C545236UL) /* "ARBFLTR6" */

/* FD_ARBFILTER_ALIGN 是 arbfilter 内存区域的对齐要求。 */

#define FD_ARBFILTER_ALIGN (128UL)

/* 程序表的「槽数」与「可配置条目上限」是分开的两个量：槽数固定且是 2 的幂
   （格式化时决定，之后不再改变），条目上限是调用方一次能提交的程序个数。条目
   上限不超过槽数的一半，表因此永远不会进入高装载率状态。

   装载率直接决定热路径的代价：开放寻址线性探测在装载率 α 下，未命中查询的期
   望探测次数约为 (1+1/(1-α)^2)/2，α=0.5 时约 2.5 次。热路径上绝大多数指令是
   未命中，所以上限必须钉在 0.5。

   程序表 128 槽 / 64 条目，每槽 36 字节，约 4.5 KiB；规则区 4096 条、每条
   12 字节，约 48 KiB。整个对象 53832 字节，按 128 字节对齐后 53888。 */
#define FD_ARBFILTER_PROG_SLOT_MAX  (128UL) /* 槽数，必须是 2 的幂 */
#define FD_ARBFILTER_PROG_ENTRY_MAX (64UL)  /* 可配置的程序 id 上限 */

/* FD_ARBFILTER_PFX_SZ_MAX 是一条指令前缀的最大字节数。Solana 上的指令判别符
   不定长：Anchor 系程序用 8 字节，dark-amm 这类程序只用 1 字节。因此前缀存的
   是「长度 + 实际字节」，比较时只比 len 个字节，不要求对齐到 8。

   FD_ARBFILTER_PFX_PER_PROG_MAX 是单个程序最多挂多少条前缀；pfx_cnt 是
   uchar（最多 255 条），而 FD_ARBFILTER_PFX_MAX 是规则区容量（按程序条目上限
   铺满最坏情况算），因此任何合法的 prog_set 请求都装得下。

   热路径代价随这个上限线性变化：判定要扫完命中程序的全部前缀（64 条 = 768
   字节，仍在 L1 内）。 */
#define FD_ARBFILTER_PFX_SZ_MAX       (8UL)
#define FD_ARBFILTER_PFX_PER_PROG_MAX (64UL)
#define FD_ARBFILTER_PFX_MAX (FD_ARBFILTER_PFX_PER_PROG_MAX*FD_ARBFILTER_PROG_ENTRY_MAX)

/* FD_ARBFILTER_SEQ_RETRY 限制读方在撞上并发写入时重试的次数。用尽后按未命中
   返回，这对过滤器是安全一侧的答案（那条指令最多不被标记）。次数必须有界，
   以免 exec 热路径出现无界自旋。 */

#define FD_ARBFILTER_SEQ_RETRY (8UL)

/* FD_ARBFILTER_POSITION_MAX 是位号的硬上界：一条指令最多 255 个账户
   （FD_TXN_INSTR_ACCT_MAX），因此合法位号是 0..=254。位号字段是 uchar，正好装得
   下。 */

#define FD_ARBFILTER_POSITION_MAX (254UL)
FD_STATIC_ASSERT( FD_ARBFILTER_POSITION_MAX<=255UL, position_fits_uchar );
FD_STATIC_ASSERT( FD_ARBFILTER_POSITION_MAX<FD_TXN_INSTR_ACCT_MAX, position_below_instr_acct_max );

/* fd_arbfilter_pfx_t 是规则区里的一条规则：一条指令前缀（len 个有效字节，其余
   补 0）加三个位号。

   位号是**该指令账户表里的第几位**（指令内的账户顺序，与
   fd_instr_info_t.accounts[] 一致）。执行期越界（>= 该指令的账户数）说明配置与
   主网指令布局不一致：那条三元组整条跳过、不写半条记录，并计 stat_hit_oor。
   len 为 0 的槽是空槽。 */

struct fd_arbfilter_pfx {
  uchar len;       /* 判别符长度 1..=8 */
  uchar pool_idx;  /* 池账户在该指令账户表里的位号 */
  uchar mint0_idx; /* 第一个 mint 的位号 */
  uchar mint1_idx; /* 第二个 mint 的位号 */
  uchar pfx[ FD_ARBFILTER_PFX_SZ_MAX ]; /* 判别符，len 之后的字节补 0 */
};
typedef struct fd_arbfilter_pfx fd_arbfilter_pfx_t;

/* fd_arbfilter_prog_t 是程序表里的一个槽：32 字节程序 id，加上它在规则区里的
   起点与条数。pfx_cnt 恒 >=1：每条规则都要说清是哪条指令（前缀）与三个位号，
   「程序命中即发布」这种粗粒度用法已经删除。 */

struct fd_arbfilter_prog {
  uchar  key[ 32UL ];
  ushort pfx_off;
  uchar  pfx_cnt;
  uchar  used;
};
typedef struct fd_arbfilter_prog fd_arbfilter_prog_t;

/* fd_arbfilter_prog_ent_t 是 fd_arbfilter_prog_set 的输入项：一个程序 id 与
   它的一组规则。每条规则 = pfx_len[j] 个前缀字节（在 pfx_data[j] 里，尾部补 0
   无所谓）+ 三个位号。调用方在栈上或堆上拼好这个数组提交，越界检查在写入前
   完成。 */

typedef struct {
  uchar key[ 32UL ];
  uchar pfx_cnt;
  uchar pfx_len [ FD_ARBFILTER_PFX_PER_PROG_MAX ];
  uchar pfx_data[ FD_ARBFILTER_PFX_PER_PROG_MAX ][ FD_ARBFILTER_PFX_SZ_MAX ];
  uchar pool_idx[ FD_ARBFILTER_PFX_PER_PROG_MAX ];
  uchar mint0_idx[ FD_ARBFILTER_PFX_PER_PROG_MAX ];
  uchar mint1_idx[ FD_ARBFILTER_PFX_PER_PROG_MAX ];
} fd_arbfilter_prog_ent_t;

struct fd_arbfilter_shmem {
  ulong magic;

  /* seqlock 序号：偶数表示配置表稳定，奇数表示某个写方正在替换它们。写方用
     CAS 从偶数抢占成奇数，写完再置成该偶数 +2，读方在查询结束后重新读取并与
     查询前的值比较。 */
  ulong version;

  ulong prog_mask; /* 恒为 FD_ARBFILTER_PROG_SLOT_MAX-1UL，格式化后不再改变 */
  ulong prog_cnt;  /* prog[] 中已使用的槽数 */

  fd_arbfilter_prog_t prog[ FD_ARBFILTER_PROG_SLOT_MAX ];

  ulong pfx_cnt;   /* pfx[] 中已使用的条数 */
  fd_arbfilter_pfx_t pfx[ FD_ARBFILTER_PFX_MAX ];

  /* 由 exec tile 在交易结束时一次折算写入，其它进程只读。四个计数器都是普通
     计数器，用 relaxed 原子操作累加，热路径因此不需要加锁。

     stat_prog 按交易累加「至少一条指令命中」的笔数（折算口径：hit_cnt>0 ||
     hits_oor>0）；stat_trunc 累加命中超过 8 条被截断的笔数；stat_hit_oor 累加
     位号越界而跳过的实例数；stat_txnfail 累加有命中却因交易失败被整条丢弃的
     记录数（0 命中的失败交易不计数）。

     对账关系：发布记录数 = stat_prog - stat_txnfail - 命中实例全因位号越界被
     跳过的交易数；最后一项不单独计数，正常情况下恒为 0，由 stat_hit_oor 现
     形。 */
  ulong stat_prog;
  ulong stat_trunc;
  ulong stat_hit_oor;
  ulong stat_txnfail;
};

typedef struct fd_arbfilter_shmem fd_arbfilter_shmem_t;

/* arbfilter_hash 把 32 字节 key 哈希成探测起点。它对 key 的四个 64 位字依次
   做 FNV-1a 混合：足以把程序 key 打散到整张表，代价是四次装载而不是 32 次逐字
   节轮。它不是密码学哈希：唯一的写方是本地受信的 `arb` 动作。

   这份实现必须与 crates/fd 的 arbfilter_hash 逐位一致（Rust 侧用它决定槽位、
   C 侧用它探测），否则写进去的 key 永远不会被命中。 */

FD_FN_PURE static inline ulong
arbfilter_hash( uchar const * key ) {
  ulong h = 0xcbf29ce484222325UL;
  for( ulong i=0UL; i<4UL; i++ ) {
    h ^= FD_LOAD( ulong, key + 8UL*i );
    h *= 0x100000001b3UL;
  }
  return h;
}

/* arbfilter_prog_find 在程序表里查 key，命中返回槽号，未命中返回 ULONG_MAX。
   空槽是探测链的终点，因此未命中只走完 key 所在的那条链，不会扫整张表。

   比较用 fd_memeq：x86 上它编译成 `repe cmpsb`，有 FSRM 的机器上对 32 字节定
   长比较比展开成 4 次 64 位装载更快。

   本函数不做 FD_FN_PURE 标注：读方在 seqlock 重试循环里反复调用它，若允许编译
   器把多次调用的装载合并，重试就失去意义。 */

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

/* arbfilter_match 判定一条指令是否命中，命中时把那条规则（前缀 + 三个位号）
   复制到 *out。

   返回 1 命中、0 未命中。判定的对象是「这条指令」而不是整笔交易：调用方在每条
   指令执行成功后调一次，命中就把 *out 的三个位号解析成三元组累积起来。

   seqlock：撞上整表替换时按 FD_ARBFILTER_SEQ_RETRY 重试，用尽按未命中处理——
   丢的是一条通知，不影响交易执行本身。程序不在表里是常态（绝大多数指令都不是
   关注的程序），一次哈希探测即结束。

   本函数不发起系统调用、不分配内存、不打日志、不加锁、不写共享内存。 */

static inline int
arbfilter_match( fd_arbfilter_shmem_t const * f,
                 uchar const *                program_id,
                 uchar const *                data,
                 ulong                        data_len,
                 fd_arbfilter_pfx_t *         out ) {
  ulong mask = f->prog_mask; /* 格式化后不再改变 */

  for( ulong retry=0UL; retry<FD_ARBFILTER_SEQ_RETRY; retry++ ) {
    ulong ver = __atomic_load_n( &f->version, __ATOMIC_ACQUIRE );
    if( FD_UNLIKELY( ver & 1UL ) ) { /* 写方正在替换 */
      FD_SPIN_PAUSE();
      continue;
    }

    int hit = 0;
    ulong slot = arbfilter_prog_find( f->prog, mask, program_id );
    if( FD_LIKELY( slot!=ULONG_MAX ) ) {
      fd_arbfilter_prog_t const * ent = &f->prog[ slot ];
      ulong off = (ulong)ent->pfx_off;
      ulong cnt = (ulong)ent->pfx_cnt;
      for( ulong i=0UL; i<cnt; i++ ) {
        fd_arbfilter_pfx_t const * pfx = &f->pfx[ off+i ];
        ulong len = (ulong)pfx->len;
        if( FD_UNLIKELY( !len || len>data_len || len>FD_ARBFILTER_PFX_SZ_MAX ) ) continue;
        /* 被关注的程序也会被没配进规则的指令调用，匹配与否没有明确偏斜，因此
           不加分支提示。 */
        if( fd_memeq( pfx->pfx, data, len ) ) { *out = *pfx; hit = 1; break; }
      }
    }

    if( FD_LIKELY( __atomic_load_n( &f->version, __ATOMIC_ACQUIRE )==ver ) ) return hit;
    /* 读到一半表被替换了：结论作废，重试。 */
  }
  return 0;
}

FD_PROTOTYPES_BEGIN

/* fd_arbfilter_{align,footprint} 返回可用作 arbfilter 的内存区域所需的对齐与
   占用字节数。 */

FD_FN_CONST ulong
fd_arbfilter_align( void );

FD_FN_CONST ulong
fd_arbfilter_footprint( void );

/* fd_arbfilter_new 在 shmem 上格式化一个空表（程序表与规则区清零、计数置 0），
   返回 shmem；对 NULL 或未对齐的 shmem 返回 NULL。 */

void *
fd_arbfilter_new( void * shmem );

/* fd_arbfilter_join 校验 magic 后返回对象指针；magic 不符时返回 NULL，不带着
   错位字段继续跑。 */

fd_arbfilter_shmem_t *
fd_arbfilter_join( void * shmem );

/* fd_arbfilter_prog_set 用 ents[0..cnt) 整表替换程序表与规则区。

   重复的程序 id 只存一份，首个出现的那组规则生效。任一条件不满足时整次请求失
   败（返回 -1）、表保持原样，不会留下半套配置：

     - cnt > FD_ARBFILTER_PROG_ENTRY_MAX；
     - 某个条目的 pfx_cnt 为 0 或超过 FD_ARBFILTER_PFX_PER_PROG_MAX；
     - 某条规则的前缀长度为 0 或超过 FD_ARBFILTER_PFX_SZ_MAX；
     - 某条规则有任一位号超过 FD_ARBFILTER_POSITION_MAX。

   调用方给的位号只按硬上界检查：这里拿不到某条指令的账户数，真正的越界在执
   行期整条跳过并计 stat_hit_oor。 */

int
fd_arbfilter_prog_set( fd_arbfilter_shmem_t *          f,
                       ulong                           cnt,
                       fd_arbfilter_prog_ent_t const * ents );

/* fd_arbfilter_prog_idx 在程序表里查 key，返回槽号；未命中、或撞上整表替换且重
   试用尽时返回 ULONG_MAX。配置工具与单测用，热路径用 arbfilter_match。 */

ulong
fd_arbfilter_prog_idx( fd_arbfilter_shmem_t const * f,
                       uchar const *                key );

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_discof_arb_fd_arbfilter_h */
