#ifndef HEADER_fd_src_discof_arb_fd_arbnotify_h
#define HEADER_fd_src_discof_arb_fd_arbnotify_h

#include <stddef.h> /* offsetof：头部字段的编译期偏移断言 */

#include "fd_arbfilter.h"

/* fd_arbnotify_t 是「命中通知环」上的定长记录。

   exec tile 在交易执行成功后把这条记录发布到一条没有消费者的 link：外部程序
   映射该 link 的 mcache/dcache，按三元组里的池地址从 accdb 的只读映射直接读账
   户数据，不必经过验证器内部的任何 tile。

   一次命中只回答一个问题：哪个池、涉及哪两个 mint。记录里每条命中就是一个三
   元组 (pool, mint0, mint1)；两个 mint 的顺序无意义，消费侧按 pair 键自行排序。
   由此得到三条贯穿全文的约定：

     - 一笔交易里每条命中的子指令产出一条三元组，同前缀被调两次就是两条，不做
       任何去重；
     - 命中之后不做新旧判据：通知到达即写池表，后写覆盖先写；
     - 记录里没有账户表、没有索引表、没有规则表，消费侧不需要知道命中的是哪个
       程序的哪条指令。

   环是不可靠的：没有消费者就没有流控，生产者不会因为读者跟不上而阻塞，读者落
   后时只能跳过陈旧记录（见 `arb watch`）。 */

/* FD_ARBNOTIFY_HIT_MAX 是一条记录最多携带的三元组条数。

   装满之后其余命中丢弃，hit_cnt 停在 8；没有单独的截断标志位——hit_cnt==8 即
   视为可能被截断。读者一律按 min(hit_cnt, FD_ARBNOTIFY_HIT_MAX) 截断后再用，
   不把共享内存里的计数值当成可信值。 */

#define FD_ARBNOTIFY_HIT_MAX (8UL)

/* 一条三元组：池地址与它的两个 mint，两个 mint 的顺序无意义。 */

struct fd_arbnotify_hit {
  uchar pool  [ 32UL ]; /* 池账户地址 */
  uchar mint0 [ 32UL ]; /* 一个 mint */
  uchar mint1 [ 32UL ]; /* 另一个 mint */
};
typedef struct fd_arbnotify_hit fd_arbnotify_hit_t;

FD_STATIC_ASSERT( sizeof(fd_arbnotify_hit_t)==96UL, notify_hit_layout );

struct fd_arbnotify {
  ulong  slot;       /* 交易所在 slot */
  uint   generation; /* 该 fork 的 generation，与 fork id 一起标识一次 fork 生命周期 */
  ushort fork_id;    /* 该交易执行时 bank 的 accdb fork id */
  uchar  hit_cnt;    /* hits[] 中有效条数 */
  uchar  _pad;       /* 恒为 0：让 sig 落在 8 字节边界上 */
  uchar  sig[ 64UL ];/* 交易签名，只供上层对账，不参与任何判定 */
  fd_arbnotify_hit_t hits[ FD_ARBNOTIFY_HIT_MAX ]; /* 命中的三元组，按指令执行顺序 */
};

typedef struct fd_arbnotify fd_arbnotify_t;

/* 记录的定长决定了 link 的 mtu：mtu 必须直接取 sizeof(fd_arbnotify_t)，
   禁止在拓扑里另写数字。

   尺寸是 16（定长头：slot 8 + generation 4 + fork_id 2 + hit_cnt 1 + pad 1）
   + 64（sig）+ 8*96（三元组）= 848，已是 8 字节对齐。dcache 的槽按 128 字节
   对齐，FD_DCACHE_SLOT_FOOTPRINT( 848 ) == 896，因此每条记录在 dcache 里占
   896 字节，环深 1024 时一条 link 约 896 KiB（两条约 1.75 MiB）。

   一条记录就是一笔交易的全部命中：没有分片，也没有账户表与规则表，读者不需要
   拼合，也不会拿到半条通知。 */

FD_STATIC_ASSERT( sizeof(fd_arbnotify_t)==848UL, notify_layout );

/* 尺寸断言挡不住「同宽字段互换」（把 generation 与 fork_id、hit_cnt 与 _pad 对
   调，sizeof 与尾部各区的起点都不变），因此头部逐字段钉住。crates/fd 的
   layout.rs 有同一组 offset 断言。 */

FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,slot)      ==  0UL, notify_slot       );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,generation)==  8UL, notify_generation );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,fork_id)   == 12UL, notify_fork_id    );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,hit_cnt)   == 14UL, notify_hit_cnt    );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,_pad)      == 15UL, notify_pad        );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,sig)       == 16UL, notify_sig        );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,hits)      == 80UL, notify_hits       );

/* FD_ARBNOTIFY_LINK_LE / FD_ARBNOTIFY_LINK_RP 是两个执行 tile 各自的出链路
   名：leader 路径的 execle tile 发布到前者，replay 路径的 execrp tile 发布到
   后者。一条 link 只允许一个生产者，因此按 tile 实例各建一条。

   FD_ARBNOTIFY_DEPTH 是一条 link 的环深度，单位是记录条数。环没有消费者时生产
   者不会阻塞，深度只决定读者最多能往回翻多少条：1024 条 × 896 B ≈ 0.9 MiB。 */

#define FD_ARBNOTIFY_LINK_LE "arb_notify"
#define FD_ARBNOTIFY_LINK_RP "arb_notify_rp"
#define FD_ARBNOTIFY_DEPTH   (1024UL)

FD_PROTOTYPES_BEGIN

/* fd_arbnotify_init 把记录清成「零命中」：整条清零后填定长头，sig 为 NULL 时
   签名区留全 0（交易没有签名）。调用方从 dcache 取出 rec（chunk 已按
   sizeof(fd_arbnotify_t) 对齐），然后按执行顺序调 fd_arbnotify_add_hit 累积。 */

static inline void
fd_arbnotify_init( fd_arbnotify_t * rec,
                   ulong            slot,
                   uint             generation,
                   ushort           fork_id,
                   uchar const *    sig ) {
  fd_memset( rec, 0, sizeof(fd_arbnotify_t) );
  rec->slot       = slot;
  rec->generation = generation;
  rec->fork_id    = fork_id;
  if( FD_LIKELY( sig ) ) fd_memcpy( rec->sig, sig, 64UL );
}

/* fd_arbnotify_add_hit 往命中缓冲末尾追加一条三元组，返回 1 表示写入、0 表示已
   满被丢弃。

   hits 是 FD_ARBNOTIFY_HIT_MAX 条三元组的裸数组、hit_cnt 是它的计数器，两者分
   开传是为了同一份实现既能填通知记录（rec->hits / &rec->hit_cnt），也能填执行器
   在 fd_txn_out_t 里的命中缓冲（txn_out->arb.hits / &txn_out->arb.hit_cnt）——
   后者不是一条完整记录，交易结束时才由 exec tile 补上 slot、fork 坐标与签名。

   命中数满 FD_ARBNOTIFY_HIT_MAX 后不再写入，hit_cnt 停在 8——没有单独的截断标
   志位，hit_cnt==8 就是「可能不全」。容量判断在这里而不是调用点，是为了让累积
   不会越写 hits[8]（那个数组后面紧邻别的字段），也让截断行为能在 test_arbfilter
   里单独测。 */

static inline int
fd_arbnotify_add_hit( fd_arbnotify_hit_t * hits,
                      uchar *              hit_cnt,
                      uchar const *        pool,
                      uchar const *        mint0,
                      uchar const *        mint1 ) {
  if( FD_UNLIKELY( *hit_cnt>=FD_ARBNOTIFY_HIT_MAX ) ) return 0;
  fd_arbnotify_hit_t * hit = &hits[ *hit_cnt ];
  fd_memcpy( hit->pool,  pool,  32UL );
  fd_memcpy( hit->mint0, mint0, 32UL );
  fd_memcpy( hit->mint1, mint1, 32UL );
  (*hit_cnt)++;
  return 1;
}

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_discof_arb_fd_arbnotify_h */
