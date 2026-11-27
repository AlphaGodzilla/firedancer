#ifndef HEADER_fd_src_discof_arb_fd_arbnotify_h
#define HEADER_fd_src_discof_arb_fd_arbnotify_h

#include <stddef.h> /* offsetof：头部字段的编译期偏移断言 */

#include "fd_arbfilter.h"

/* fd_arbnotify_t 是「命中通知环」上的定长记录。

   执行 tile 在交易提交后用 fd_arbfilter_collect 判定这笔交易命中了什么：
   命中规则是「程序 + 指令前缀」（指令轨迹里某条指令的 program 与该程序
   配置的前缀都命中），或者退一步「热池账户出现在会被提交的账户里」。命中
   之后，记录带上三层账户信息（形状照抄 Solana Message）、命中的 (程序, 前缀)
   规则，以及这笔交易所属的账户库 fork 坐标，发布到一条没有消费者的 link。外部
   程序映射该 link 的 mcache/dcache，用记录里的 key 从 accdb 的只读映射直接读账
   户数据，不必经过验证器内部的任何 tile。

   三层账户信息是：

     account_keys[]  交易级去重账户表（最多 FD_ARBNOTIFY_KEY_MAX 个）
     indices[]       各实例的 1 字节引用拼在一起，每个字节是 account_keys 的下标
     hits[]          指令实例表：哪条规则 + 在 indices 里占的哪一段

   为什么必须分实例：同一个 program+prefix 可以被一笔交易里的多条指令调用、各自
   的账户不同（pump_amm 一笔交易两次 swap 打两个池）。只发布账户并集的话「哪几个
   账户属于第一次调用」就丢了，消费侧只能靠「键数多于位号数」去猜第二只池，猜错
   就刷新错池——而错池的价格看起来完全正常。

   账户表的口径由命中路径决定：程序规则命中时是各实例位图选中账户的并集（bit i =
   这条指令的第 i 个账户，只读、未被改动的也算，配它的人就是要它）；热账户表命中
   时是这笔交易所有会被提交进 bank 的账户，此时只有一条实例、归属为 NONE。

   环是不可靠的：没有消费者就没有流控，生产者不会因为读者跟不上而阻塞，
   读者落后时只能跳过陈旧记录（见 `arb watch`）。 */

/* FD_ARBNOTIFY_KEY_MAX 是一条记录最多携带的账户条数。取
   MAX_TX_ACCOUNT_LOCKS（64）：一笔交易最多锁定这么多个账户，因此热账户路径
   要发布的「全部会被提交的账户」装得下一条记录，不需要分片。

   下面这条断言是**有意的**编译期闸门：账户锁上限（V1 交易 4096 字节、无地址
   查找表，账户数会上涨）一旦超过记录宽度，构建就会在这里失败，而不是让读者
   静默少一批账户。修法是把 FD_ARBNOTIFY_KEY_MAX 加到 >= MAX_TX_ACCOUNT_LOCKS、
   同步记录尺寸与 FD_ARBFILTER_MAGIC、并更新 crates/fd 的同名常量（dcache 每
   条记录占 128 字节对齐后的槽，2816 B/64 账户是当前的取值）。

   发布侧仍保留截断保护与 FD_ARBNOTIFY_FLAG_TRUNCATED 位：调用方给的缓冲比记录
   窄（单测与将来更宽的账户表）时按截断处理，不会写越界。 */

#define FD_ARBNOTIFY_KEY_MAX (64UL)
FD_STATIC_ASSERT( FD_ARBNOTIFY_KEY_MAX>=MAX_TX_ACCOUNT_LOCKS, notify_covers_txn_accounts );

/* FD_ARBNOTIFY_RULE_MAX 是一条记录最多携带的命中规则条数。一笔多跳交易可能
   同时命中若干组 (程序, 前缀)；超出时只记前若干条，命中结论与账户列表不受
   影响。 */

#define FD_ARBNOTIFY_RULE_MAX FD_ARBFILTER_RULE_MAX

/* FD_ARBNOTIFY_IDX_MAX 是索引表的总条数：所有实例的账户引用拼在一起。每条实例
   在表里占 [idx_off, idx_off+idx_len)，上限由 FD_ARBNOTIFY_HIT_MAX 条实例各选
   位图盯住的账户数决定（真实规则选 1..16 个，16 条实例满额约 112 条），256 留了
   两倍余量。

   引用与实例里的 idx_off / idx_len 都是 uchar，因此引用条数与单条实例的账户数都
   不会超过 255；账户表下标同理由 uchar 承载，FD_ARBNOTIFY_KEY_MAX 必须 <= 256。 */

/* 索引表 256 格，但 idx_cnt 是 uchar，因此实际可用 255 条引用；最后一格是容量冗
   余，随结构 8 字节对齐一起吃掉（fill 按 255 截断并置 TRUNCATED）。 */
#define FD_ARBNOTIFY_IDX_MAX (256UL)
FD_STATIC_ASSERT( FD_ARBNOTIFY_KEY_MAX<=256UL, notify_keys_fit_a_byte_index );

/* FD_ARBNOTIFY_HIT_MAX 是一条记录最多携带的「指令实例」条数。一次实例 = 交易里
   一条被执行、且 (程序, 前缀) 命中的指令；同一条规则被两条指令调用就是两条实例。
   取 16 是容量取舍不是语义边界：装不下时多出来的实例丢掉并置 TRUNCATED。 */

#define FD_ARBNOTIFY_HIT_MAX (16UL)

/* FD_ARBNOTIFY_FLAG_TRUNCATED 表示有信息没装进这条记录：账户表、索引表、实例表
   或规则表被截断，或者某条命中规则没记下来导致它的实例只能标 NONE 归属。记录不拆
   分，读者把这一位置位当成「这条通知可能不全」处理。 */

#define FD_ARBNOTIFY_FLAG_TRUNCATED (0x1U)

/* hits[].rule_idx 里的哨兵值是 FD_ARBFILTER_KEY_RULE_NONE（定义在
   fd_arbfilter.h，与 fd_arbfilter_collect 的返回值同一套语义）：这条实例来自
   热账户表，或者调用方没有提供归属信息。 */

struct fd_arbnotify {
  ulong  slot;             /* 交易所在 slot */
  ulong  bank_seq;         /* bank 序号，同一 slot 内排序用 */
  ulong  order_key;        /* 排序键，两条执行路径的语义不同，见下方说明 */
  uint   accdb_generation; /* 该 fork 的 generation，与 fork id 一起标识一次 fork 生命周期 */
  ushort accdb_fork_id;    /* 该交易执行时 bank 的 accdb fork id */
  ushort matched;          /* FD_ARBFILTER_BIT_* 位掩码，含只读命中 */
  uchar  key_cnt;          /* keys[] 中有效条数，已去重 */
  uchar  rule_cnt;         /* rules[] 中有效条数 */
  uchar  hit_cnt;          /* hits[] 中有效条数（一条 = 一次指令实例） */
  uchar  idx_cnt;          /* indices[] 中有效条数 */
  uchar  flags;            /* FD_ARBNOTIFY_FLAG_* */
  uchar  _pad[ 3 ];
  uchar  sig[ 64 ];        /* 交易签名，供外部程序对账 */
  uchar  keys[ FD_ARBNOTIFY_KEY_MAX ][ 32 ];   /* 交易级去重账户表（口径见文件头） */
  uchar  indices[ FD_ARBNOTIFY_IDX_MAX ];      /* 各实例的 1 字节账户引用，已拼在一起 */
  fd_arbfilter_hit_t  hits [ FD_ARBNOTIFY_HIT_MAX  ]; /* 指令实例表：规则 + 引用段起止 */
  fd_arbfilter_rule_t rules[ FD_ARBNOTIFY_RULE_MAX ]; /* 命中的 (程序, 指令前缀)，按前缀去重 */
};

typedef struct fd_arbnotify fd_arbnotify_t;

/* 记录的定长决定了 link 的 mtu：mtu 必须直接取 sizeof(fd_arbnotify_t)，
   禁止在拓扑里另写数字。

   尺寸是 40（定长字段，含 3 字节对齐填充）+ 64（sig）+ 64*32（账户表）
   + 256（引用表）+ 16*4（实例表）+ 8*41（规则：32 字节程序 + 1 字节长度 +
   8 字节前缀）= 2800，已是 8 字节对齐。dcache 的槽按 128 字节对齐，
   FD_DCACHE_SLOT_FOOTPRINT( 2800 ) == 2816，因此每条记录在 dcache 里占
   2816 字节，环深 1024 时一条 link 约 2.75 MiB。这一份内存换来的是「一条
   记录就是一笔交易的完整结算」——不再有 part/more 分片，读者不需要拼合与
   丢弃半条通知，也能分辨「同一条规则被两条指令调用」这种形状。

   与旧记录（2544 字节、keys[] + key_rule[] + rules[]）相比多出 256 字节，
   换来的是实例表：旧记录只能表达一条规则一份账户并集，实例边界靠读者猜。

   order_key 是跨环恢复顺序的键：冲突的交易由调度器串行执行，但可能落在不同
   execrp tile 的环里，读者按环轮询会把它们的观察顺序打乱，用 (slot, order_key)
   排序才能还原区块顺序。

   两条路径的语义**不同**，读者必须按来源理解：

     回放路径（execrp，生产环境唯一来源）：区块内的 0 起始位置，就是权威顺序。
     出块路径（execle，只在本地 dev 集群出现）：pack 以来累计的交易计数，单调
       递增但不是区块内位置——leader 路径的 pack 阶段没有区块内位置可传。
       用它的相对大小排序仍然正确，但不要当作下标使用。

   外部读者必须先用 props 里的 rec_sz 校验本结构体的尺寸再解读记录：记录是
   定长裸布局，尺寸不一致时字段偏移全部失效。 */

FD_STATIC_ASSERT( sizeof(fd_arbfilter_rule_t)==41UL,  arbnotify_rule_layout );
FD_STATIC_ASSERT( sizeof(fd_arbfilter_hit_t)==4UL,    arbnotify_hit_layout );
FD_STATIC_ASSERT( sizeof(fd_arbnotify_t)==2800UL,     arbnotify_layout );

/* 尺寸断言挡不住「同宽字段互换」：把 key_cnt 与 hit_cnt 对调、或把
   accdb_generation 与 accdb_fork_id 对调，sizeof 与尾部各区起点都不变，只有
   字段语义变了。crates/fd 的 offset_of! 断言只钉了 sig / keys / indices /
   hits / rules 五个锚点，同样漏掉头部。因此这里逐字段钉住头部字节偏移，两侧
   的对应断言在 crates/fd/src/layout.rs 的 record_field_offsets。 */
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,order_key       )== 16UL, arbnotify_order_key );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,accdb_generation)== 24UL, arbnotify_generation );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,accdb_fork_id   )== 28UL, arbnotify_fork_id );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,matched         )== 30UL, arbnotify_matched );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,key_cnt         )== 32UL, arbnotify_key_cnt );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,rule_cnt        )== 33UL, arbnotify_rule_cnt );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,hit_cnt         )== 34UL, arbnotify_hit_cnt );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,idx_cnt         )== 35UL, arbnotify_idx_cnt );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,flags           )== 36UL, arbnotify_flags );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,sig             )== 40UL, arbnotify_sig );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,keys            )==104UL, arbnotify_keys );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,indices         )==2152UL, arbnotify_indices );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,hits            )==2408UL, arbnotify_hits );
FD_STATIC_ASSERT( offsetof(fd_arbnotify_t,rules           )==2472UL, arbnotify_rules );

/* FD_ARBNOTIFY_LINK_LE / FD_ARBNOTIFY_LINK_RP 是两个执行 tile 各自的出链
   路名：leader 路径的 execle tile 发布到前者，replay 路径的 execrp tile
   发布到后者。一条 link 只允许一个生产者，因此按 tile 实例各建一条。

   FD_ARBNOTIFY_DEPTH 是一条 link 的环深度，单位是记录条数。 */

#define FD_ARBNOTIFY_LINK_LE "arb_notify"
#define FD_ARBNOTIFY_LINK_RP "arb_notify_rp"
#define FD_ARBNOTIFY_DEPTH   (1024UL)

FD_PROTOTYPES_BEGIN

/* fd_arbnotify_fill 把一条记录写进 rec 并返回 rec。

   rec 由调用方从 dcache 取，chunk 已经按 fd_arbnotify_t 对齐。fill 先把整条记录
   清零，再写各字段与四张表（账户表、引用表、实例表、规则表），尾部未用到的槽与填
   充字节因此都是确定的 0。

   四张表的条数（key_cnt / idx_cnt / hit_cnt / rule_cnt）任一超过对应容量时只写前
   面的部分，并把 flags 的 FD_ARBNOTIFY_FLAG_TRUNCATED 置位：账户表是下游要读的
   那批账户、实例表是它的分组，丢掉任何一个都会让读者少读一个账户或错解一次调用，
   因此这个位必须能被看到。正常路径上都不会溢出——热账户路径的账户数不超过
   MAX_TX_ACCOUNT_LOCKS，程序规则路径更少；实例数受一条交易里命中指令数约束；规则
   数受程序表里配了规则的程序数约束。

   实例的 idx_off / idx_len 按 idx_cnt 截断，rule_idx 落在规则表之外（>= rule_cnt）
   时按 FD_ARBFILTER_KEY_RULE_NONE 写：读者据此得到「这条实例没有归属」，而不是顺着
   无效下标去解 rules[]。实例表按 (程序, 前缀) 去重是**发布侧的责任**（见
   fd_arbfilter_collect）：读者会把 rule_idx 当成重建后规则表的下标，写侧留重复条目会
   让它静默指到相邻规则。

   truncated 由调用方给出，表示信息在过滤器判定阶段就已被截断（要发布的账户/实例/规
   则多于调用方缓冲的容量）。它与上面几种「传进来的条数超容量」等价，一并落到同一个
   TRUNCATED 位上。

   sig 指向 64 字节签名，为 NULL 时签名区写全 0（交易没有签名）。keys 是扁平的账户字
   节串（每条 32 字节，与 fd_arbfilter_collect 的 keys 出参同一写法），indices 是扁平
   的 1 字节引用串，hits / rules 是指针数组；任一指针为 NULL 时按对应条数为 0 处理。
   用扁平指针而不是 `uchar (*)[32]` 是因为后者在 C2X 之前不允许用「非 const 的数组的
   数组」实参（GCC 严格构建会以 -Wpedantic 报错）。 */

static inline fd_arbnotify_t *
fd_arbnotify_fill( fd_arbnotify_t *             rec,
                   ulong                        slot,
                   ulong                        bank_seq,
                   ulong                        order_key,
                   ushort                       accdb_fork_id,
                   uint                         accdb_generation,
                   ushort                       matched,
                   uchar const *                sig,
                   uchar const *                keys,      /* key_cnt 条，32 字节步长 */
                   ulong                        key_cnt,
                   uchar const *                indices,   /* idx_cnt 条，1 字节步长 */
                   ulong                        idx_cnt,
                   fd_arbfilter_hit_t const *   hits,
                   ulong                        hit_cnt,
                   fd_arbfilter_rule_t const *  rules,
                   ulong                        rule_cnt,
                   int                          truncated ) {
  fd_memset( rec, 0, sizeof(fd_arbnotify_t) );

  /* 指针为空时条数按 0 处理（见上方文档）：否则「传 NULL + 非零条数」会被
     误判成截断。 */
  ulong keys_want  = keys    ? key_cnt  : 0UL;
  ulong idx_want   = indices ? idx_cnt  : 0UL;
  ulong hit_want   = hits    ? hit_cnt  : 0UL;
  ulong rules_want = rules   ? rule_cnt : 0UL;
  ulong keys_n  = fd_ulong_min( keys_want,  FD_ARBNOTIFY_KEY_MAX  );
  ulong idx_n   = fd_ulong_min( idx_want,   FD_ARBNOTIFY_IDX_MAX-1UL ); /* 计数是 uchar */
  ulong hit_n   = fd_ulong_min( hit_want,   FD_ARBNOTIFY_HIT_MAX  );
  ulong rules_n = fd_ulong_min( rules_want, FD_ARBNOTIFY_RULE_MAX );

  rec->slot             = slot;
  rec->bank_seq         = bank_seq;
  rec->order_key        = order_key;
  rec->accdb_generation = accdb_generation;
  rec->accdb_fork_id    = accdb_fork_id;
  rec->matched          = matched;

  if( FD_LIKELY( sig ) ) fd_memcpy( rec->sig, sig, 64UL );

  for( ulong i=0UL; i<keys_n; i++ ) fd_memcpy( rec->keys[ i ], keys + i*32UL, 32UL );
  rec->key_cnt = (uchar)keys_n;

  for( ulong i=0UL; i<idx_n; i++ ) rec->indices[ i ] = indices[ i ];
  rec->idx_cnt = (uchar)idx_n;

  for( ulong i=0UL; i<hit_n; i++ ) {
    fd_arbfilter_hit_t hit = hits[ i ];
    ulong off = fd_ulong_min( (ulong)hit.idx_off, idx_n );
    ulong len = fd_ulong_min( (ulong)hit.idx_len, idx_n-off );
    if( FD_UNLIKELY( (ulong)hit.rule_idx>=rules_n ) ) hit.rule_idx = (uchar)FD_ARBFILTER_KEY_RULE_NONE;
    hit.idx_off = (uchar)off;
    hit.idx_len = (uchar)len;
    hit._pad    = 0U;
    rec->hits[ i ] = hit;
  }
  rec->hit_cnt = (uchar)hit_n;

  for( ulong i=0UL; i<rules_n; i++ ) rec->rules[ i ] = rules[ i ];
  rec->rule_cnt = (uchar)rules_n;

  if( FD_UNLIKELY( truncated ||
                   keys_n !=keys_want  || idx_n  !=idx_want ||
                   hit_n  !=hit_want   || rules_n!=rules_want ) )
    rec->flags |= FD_ARBNOTIFY_FLAG_TRUNCATED;

  return rec;
}

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_discof_arb_fd_arbnotify_h */
