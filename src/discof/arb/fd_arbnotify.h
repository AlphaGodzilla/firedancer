#ifndef HEADER_fd_src_discof_arb_fd_arbnotify_h
#define HEADER_fd_src_discof_arb_fd_arbnotify_h

#include "fd_arbfilter.h"

/* fd_arbnotify_t 是「命中通知环」上的定长记录。

   执行 tile 在交易提交后用 fd_arbfilter_collect 判定这笔交易命中了什么：
   命中规则是「程序 + 指令前缀」（指令轨迹里某条指令的 program 与该程序
   配置的前缀都命中），或者退一步「热池账户出现在会被提交的账户里」。命中
   之后，记录带上**要关注的账户**（最多 FD_ARBNOTIFY_KEY_MAX 个）、每个账户
   归属的规则下标、命中的 (程序, 前缀) 规则，以及这笔交易所属的账户库 fork
   坐标，发布到一条没有消费者的 link。外部程序映射该 link 的 mcache/dcache，
   用记录里的 key 从 accdb 的只读映射直接读账户数据，不必经过验证器内部的
   任何 tile。

   账户列表的口径由命中路径决定：程序规则命中时是该规则 u64 位图选中的那几个
   账户（bit i = 这条指令的第 i 个账户，只读、未被改动的也算，配它的人就是要
   它）；热账户表命中时是这笔交易所有会被提交进 bank 的账户。

   环是不可靠的：没有消费者就没有流控，生产者不会因为读者跟不上而阻塞，
   读者落后时只能跳过陈旧记录（见 `arb watch`）。 */

/* FD_ARBNOTIFY_KEY_MAX 是一条记录最多携带的账户条数。取
   MAX_TX_ACCOUNT_LOCKS（64）：一笔交易最多锁定这么多个账户，因此热账户路径
   要发布的「全部会被提交的账户」装得下一条记录，不需要分片。

   下面这条断言是**有意的**编译期闸门：账户锁上限（V1 交易 4096 字节、无地址
   查找表，账户数会上涨）一旦超过记录宽度，构建就会在这里失败，而不是让读者
   静默少一批账户。修法是把 FD_ARBNOTIFY_KEY_MAX 加到 >= MAX_TX_ACCOUNT_LOCKS、
   同步记录尺寸与 FD_ARBFILTER_MAGIC、并更新 crates/fd 的同名常量（dcache 每
   条记录占 128 字节对齐后的槽，2560 B/64 账户是当前的取值）。

   发布侧仍保留截断保护与 FD_ARBNOTIFY_FLAG_TRUNCATED 位：调用方给的缓冲比记录
   窄（单测与将来更宽的账户表）时按截断处理，不会写越界。 */

#define FD_ARBNOTIFY_KEY_MAX (64UL)
FD_STATIC_ASSERT( FD_ARBNOTIFY_KEY_MAX>=MAX_TX_ACCOUNT_LOCKS, notify_covers_txn_accounts );

/* FD_ARBNOTIFY_RULE_MAX 是一条记录最多携带的命中规则条数。一笔多跳交易可能
   同时命中若干组 (程序, 前缀)；超出时只记前若干条，命中结论与账户列表不受
   影响。 */

#define FD_ARBNOTIFY_RULE_MAX FD_ARBFILTER_RULE_MAX

/* FD_ARBNOTIFY_FLAG_TRUNCATED 表示有信息没装进这条记录：账户列表被截断、
   规则列表被截断，或者某条命中规则没记下来导致它的账户只能标 NONE 归属。
   记录不拆分，读者把这一位置位当成「这条通知可能不全」处理。 */

#define FD_ARBNOTIFY_FLAG_TRUNCATED (0x1U)

/* key_rule[] 里的哨兵值是 FD_ARBFILTER_KEY_RULE_NONE（定义在
   fd_arbfilter.h，与 fd_arbfilter_collect 的返回值同一套语义）：该账户来自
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
  uchar  flags;            /* FD_ARBNOTIFY_FLAG_* */
  uchar  _pad;
  uchar  sig[ 64 ];        /* 交易签名，供外部程序对账 */
  uchar  keys[ FD_ARBNOTIFY_KEY_MAX ][ 32 ];   /* 要关注的账户（口径见文件头） */
  uchar  key_rule[ FD_ARBNOTIFY_KEY_MAX ];     /* keys[i] 属于 rules[key_rule[i]]，NONE=热账户表 */
  fd_arbfilter_rule_t rules[ FD_ARBNOTIFY_RULE_MAX ]; /* 命中的 (程序, 指令前缀) */
};

typedef struct fd_arbnotify fd_arbnotify_t;

/* 记录的定长决定了 link 的 mtu：mtu 必须直接取 sizeof(fd_arbnotify_t)，
   禁止在拓扑里另写数字。

   尺寸是 36（定长字段，含 4 字节对齐填充）+ 64（sig）+ 64*32（账户）
   + 64*1（每个账户的规则归属）+ 8*41（规则：32 字节程序 + 1 字节长度 +
   8 字节前缀）= 2540，按 8 字节对齐到 2544。dcache 的槽按 128 字节对齐，
   FD_DCACHE_SLOT_FOOTPRINT( 2544 ) == 2560，因此每条记录在 dcache 里占
   2560 字节（归属信息正好用掉了旧记录的槽内空隙，环内存不因此增加）：比 376 字节的旧记录大一个
   量级，环深 1024 时一条 link 约 2.5 MiB。这一份内存换来的是「一条记录就是
   一笔交易的完整结果」——不再有 part/more 分片，读者不需要拼合与丢弃半条
   通知。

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
FD_STATIC_ASSERT( sizeof(fd_arbnotify_t)==2544UL,     arbnotify_layout );

/* FD_ARBNOTIFY_LINK_LE / FD_ARBNOTIFY_LINK_RP 是两个执行 tile 各自的出链
   路名：leader 路径的 execle tile 发布到前者，replay 路径的 execrp tile
   发布到后者。一条 link 只允许一个生产者，因此按 tile 实例各建一条。

   FD_ARBNOTIFY_DEPTH 是一条 link 的环深度，单位是记录条数。 */

#define FD_ARBNOTIFY_LINK_LE "arb_notify"
#define FD_ARBNOTIFY_LINK_RP "arb_notify_rp"
#define FD_ARBNOTIFY_DEPTH   (1024UL)

FD_PROTOTYPES_BEGIN

/* fd_arbnotify_fill 把一条记录写进 rec 并返回 rec。

   rec 由调用方从 dcache 取，chunk 已经按 fd_arbnotify_t 对齐。fill 先把
   整条记录清零，再写各字段、keys[0..key_cnt) 与 rules[0..rule_cnt)，尾部未
   用到的 key 槽、规则槽与填充字节因此都是确定的 0。

   key_cnt 超过 FD_ARBNOTIFY_KEY_MAX、或 rule_cnt 超过
   FD_ARBNOTIFY_RULE_MAX 时只写前面的部分，并把 flags 的
   FD_ARBNOTIFY_FLAG_TRUNCATED 置位：账户列表是下游要读的那批账户，丢掉一个
   就等于漏读一个账户，因此这个位必须能被读者看到。正常路径上两者都不会溢出
   ——热账户路径的账户数不会超过 MAX_TX_ACCOUNT_LOCKS，程序规则路径更少（一条
   指令的账户数上限），规则数受程序表里配了规则的程序数约束。

   truncated 由调用方给出，表示账户列表在过滤器判定阶段就已被截断（要发布的
   账户多于一条记录的容量）。它与上面两种「传进来的条数超容量」等价，
   一并落到同一个 TRUNCATED 位上。

   key_rule 与 keys 一一对应（keys[i] 是 rules[key_rule[i]] 选出来的，
   FD_ARBFILTER_KEY_RULE_NONE 表示来自热账户表）。为 NULL 时全部写 NONE；
   值落到规则列表之外（>= rule_cnt）也按 NONE 写，避免读者顺着无效下标去
   解 rules[]。

   sig 指向 64 字节签名，为 NULL 时签名区写全 0（交易没有签名）。keys 是扁平
   的账户字节串（每条 32 字节，与 fd_arbfilter_collect 的 keys 出参同一写法），
   为 NULL 时按 key_cnt==0 处理，rules 同理。用扁平指针而不是 `uchar (*)[32]`
   是因为后者在 C2X 之前不允许用「非 const 的数组的数组」实参（GCC 严格构建会
   以 -Wpedantic 报错）。 */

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
                   uchar const *                key_rule,
                   ulong                        key_cnt,
                   fd_arbfilter_rule_t const *  rules,
                   ulong                        rule_cnt,
                   int                          truncated ) {
  fd_memset( rec, 0, sizeof(fd_arbnotify_t) );

  /* 指针为空时条数按 0 处理（见上方文档）：否则「传 NULL + 非零条数」会被
     误判成截断。 */
  ulong keys_want  = keys  ? key_cnt  : 0UL;
  ulong rules_want = rules ? rule_cnt : 0UL;
  ulong keys_n  = fd_ulong_min( keys_want,  FD_ARBNOTIFY_KEY_MAX  );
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

  fd_memset( rec->key_rule, FD_ARBFILTER_KEY_RULE_NONE, sizeof(rec->key_rule) );
  if( FD_LIKELY( key_rule ) ) for( ulong i=0UL; i<keys_n; i++ ) {
    uchar idx = key_rule[ i ];
    if( idx<rules_n ) rec->key_rule[ i ] = idx;
  }

  for( ulong i=0UL; i<rules_n; i++ ) rec->rules[ i ] = rules[ i ];
  rec->rule_cnt = (uchar)rules_n;

  if( FD_UNLIKELY( truncated || keys_n!=keys_want || rules_n!=rules_want ) ) rec->flags |= FD_ARBNOTIFY_FLAG_TRUNCATED;

  return rec;
}

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_discof_arb_fd_arbnotify_h */
