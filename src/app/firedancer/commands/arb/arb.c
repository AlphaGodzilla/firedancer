#include "../../../shared/fd_config.h"
#include "../../../shared/fd_action.h"
#include "../../../shared/fd_bootinfo.h"

#include "../../../../disco/topo/fd_topo.h"
#include "../../../../tango/fseq/fd_fseq.h"
#include "../../../../discof/arb/fd_arbfilter.h"
#include "../../../../discof/arb/fd_arbnotify.h"
#include "../../../../tango/mcache/fd_mcache.h"
#include "../../../../tango/dcache/fd_dcache.h"
#include "../../../../flamenco/accdb/fd_accdb.h"
#include "../../../../flamenco/accdb/fd_accdb_shmem.h"
#include "../../../../flamenco/accdb/fd_accdb_private.h" /* fd_accdb_shmem_t::root_fork_id */
#include "../../../../flamenco/runtime/fd_executor.h"          /* fd_executor_pubkey_is_native_builtin */
#include "../../../../flamenco/runtime/fd_public_programs.h"     /* fd_pubkey_is_public_program, fd_pubkey_is_native_runtime_program */
#include "../../../../flamenco/runtime/program/fd_precompiles.h" /* fd_executor_lookup_native_precompile_program */
#include "../../../../flamenco/runtime/fd_runtime_const.h"
#include "../../../../flamenco/runtime/fd_bank_ro_ffi.h"
#include "../../../../ballet/base58/fd_base58.h"
#include "../../../../util/pod/fd_pod.h"
#include "../../../../util/pod/fd_pod_format.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* arb_cmd_fn 在没有子命令时打印本动作自己的帮助。 */
extern action_t fd_action_arb;

/* `arb` 是验证器之外的诊断工具，直接读写运行中验证器的共享内存：
   filter-dump 转储过滤器配置与统计，filter-set 热替换配置，account 经
   只读 accdb join 读出一个账户。三条路径都不启动 tile、不建立链接。 */

/* 命令行上限定义在 fd_action.h（fdctl_shared 层，不依赖 discof），这里
   把它们与 arbfilter 对象的实际容量钉在一起：任何一侧改动都会编译失败。 */

FD_STATIC_ASSERT( FD_ACTION_ARB_PROG_MAX==FD_ARBFILTER_PROG_ENTRY_MAX,   arb_prog_max  );
FD_STATIC_ASSERT( FD_ACTION_ARB_ACCT_MAX==FD_ARBFILTER_ACCT_ENTRY_MAX,   arb_acct_max  );

/* arb_join_filter 把 arbfilter 工作区按 mode 映射进本进程，返回其中的
   过滤器对象。mode 为 FD_SHMEM_JOIN_MODE_READ_ONLY 时只允许读取。 */

static fd_arbfilter_shmem_t *
arb_join_filter( config_t * config,
                 int        mode ) {
  fd_topo_t * topo = &config->topo;

  ulong wksp_id = fd_topo_find_wksp( topo, "arbfilter" );
  if( FD_UNLIKELY( wksp_id==ULONG_MAX ) )
    FD_LOG_ERR(( "workspace `arbfilter` not found in the topology, the running validator was built "
                 "before arbfilter existed or is running a different binary" ));

  ulong obj_id = fd_pod_query_ulong( topo->props, "arbfilter", ULONG_MAX );
  if( FD_UNLIKELY( obj_id==ULONG_MAX ) )
    FD_LOG_ERR(( "arbfilter object not found in the topology properties" ));

  fd_topo_join_workspace( topo, &topo->workspaces[ wksp_id ], mode, FD_TOPO_CORE_DUMP_LEVEL_DISABLED );

  fd_arbfilter_shmem_t * filter = fd_arbfilter_join( fd_topo_obj_laddr( topo, obj_id ) );
  if( FD_UNLIKELY( !filter ) )
    FD_LOG_ERR(( "failed to join the arbfilter object, the running validator is probably using an "
                 "incompatible version of this binary" ));

  return filter;
}

/* arb_print_filter 打印过滤器当前的配置与统计。stat_ns 保留在对象里但恒为
   0，打印出来会被读成「匹配耗时 0 ns」，因此不输出。统计由 exec tile 并发
   累加，这里按 relaxed 语义各读一次，得到的是转储瞬间的近似值。 */

static void
arb_print_filter( fd_arbfilter_shmem_t const * filter ) {
  printf( "version   %lu\n", filter->version );
  printf( "programs  %lu / %lu entries, prefixes %lu / %lu\n",
          filter->prog_cnt, FD_ARBFILTER_PROG_ENTRY_MAX,
          filter->pfx_cnt,  FD_ARBFILTER_PFX_MAX );
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_SLOT_MAX; i++ ) {
    fd_arbfilter_prog_t const * prog = &filter->prog[ i ];
    if( !prog->used ) continue;
    FD_BASE58_ENCODE_32_BYTES( prog->key, prog_b58 );
    printf( "  [%lu] %s", i, prog_b58 );
    if( FD_UNLIKELY( !prog->pfx_cnt ) ) {
      /* prog_set 拒绝这种条目，出现它只可能是别的进程写坏了对象。 */
      printf( " (no rules installed)\n" );
      continue;
    }
    /* 表是从共享内存里裸读的（诊断工具不加 seqlock 保护），前缀坐标可能是
       写方替换中的中间值：越界的坐标按「没有前缀」打印，不跟着它读内存。 */
    ulong off     = (ulong)prog->pfx_off;
    ulong pfx_cnt = (ulong)prog->pfx_cnt;
    if( FD_UNLIKELY( off + pfx_cnt > FD_ARBFILTER_PFX_MAX ) ) { printf( " (prefixes being replaced)\n" ); continue; }
    for( ulong j=0UL; j<pfx_cnt; j++ ) {
      fd_arbfilter_pfx_t const * pfx = &filter->pfx[ off + j ];
      printf( "%s", j ? " | " : " rules=" );
      for( ulong b=0UL; b<(ulong)pfx->len; b++ ) printf( "%02x", (uint)pfx->pfx[ b ] );
      /* 位图按「该指令的第 i 个账户」打印成下标列表，比一位十六进制好读。 */
      printf( " accounts=" );
      if( FD_UNLIKELY( !pfx->bitmap ) ) printf( "none" );
      else {
        int first = 1;
        for( ulong b=0UL; b<64UL; b++ ) {
          if( !( pfx->bitmap & (1UL<<b) ) ) continue;
          printf( "%s%lu", first ? "" : ",", b );
          first = 0;
        }
      }
    }
    printf( "\n" );
  }

  printf( "accounts  %lu / %lu entries\n", filter->acct_cnt, FD_ARBFILTER_ACCT_ENTRY_MAX );
  for( ulong i=0UL; i<FD_ARBFILTER_ACCT_SLOT_MAX; i++ ) {
    if( !filter->acct[ i ].used ) continue;
    FD_BASE58_ENCODE_32_BYTES( filter->acct[ i ].key, acct_b58 );
    printf( "  [%lu] %s\n", i, acct_b58 );
  }

  /* 三个计数器按交易互斥累加，恒有 stat_prog + stat_acct + stat_skip ==
     执行过的交易数；命中的交易再分两类，stat_prog + stat_acct ==
     stat_published + stat_noacct 恒成立（stat_noacct 是命中但没有任何账户会
     被提交、因而没有发布记录的交易）。stat_pfxmiss、stat_bm_oor 与
     stat_traceovf 是诊断用的：分别说明程序配上了但前缀对不上、规则位图要求
     的账户下标超出这笔交易的账户表、指令轨迹溢出被截断。 */
  printf( "stat_prog %lu\n",      FD_VOLATILE_CONST( filter->stat_prog ) );
  printf( "stat_pfxmiss %lu\n",   FD_VOLATILE_CONST( filter->stat_pfxmiss ) );
  /* 规则位图要求的账户下标 >= 这笔交易的账户数：位图与指令账户布局对不上。 */
  printf( "stat_bm_oor %lu\n",    FD_VOLATILE_CONST( filter->stat_bm_oor ) );
  printf( "stat_acct %lu\n",      FD_VOLATILE_CONST( filter->stat_acct ) );
  printf( "stat_skip %lu\n",      FD_VOLATILE_CONST( filter->stat_skip ) );
  printf( "stat_published %lu\n", FD_VOLATILE_CONST( filter->stat_published ) );
  printf( "stat_noacct %lu\n",    FD_VOLATILE_CONST( filter->stat_noacct ) );
  printf( "stat_traceovf %lu\n",  FD_VOLATILE_CONST( filter->stat_traceovf ) );
  /* 账户列表装不下一条记录（64 个槽）的交易笔数：这些记录带 TRUNCATED 位。 */
  printf( "stat_trunc %lu\n",     FD_VOLATILE_CONST( filter->stat_trunc ) );
}

static void
arb_filter_dump( config_t * config ) {
  fd_arbfilter_shmem_t const * filter = arb_join_filter( config, FD_SHMEM_JOIN_MODE_READ_ONLY );
  arb_print_filter( filter );
}

/* arb_hex_nibble 把一个十六进制数字转成值，非法字符返回 ULONG_MAX。 */

static inline ulong
arb_hex_nibble( char c ) {
  if( c>='0' && c<='9' ) return (ulong)( c-'0' );
  if( c>='a' && c<='f' ) return (ulong)( c-'a'+10 );
  if( c>='A' && c<='F' ) return (ulong)( c-'A'+10 );
  return ULONG_MAX;
}

/* arb_decode_prefix 把 `--prog <pubkey>:<hex>` 的后缀解成一条指令前缀，
   返回字节数（1..FD_ARBFILTER_PFX_SZ_MAX），并把定长 8 字节写进 pfx（尾部
   补 0）。任何非法输入直接退出：此时运行中的过滤表还没有被动过。

   前缀是「指令数据开头的这几个字节」，长度由调用方按程序的判别符决定：
   Anchor 系程序 8 字节，dark-amm 这类 1 字节。因此这里不做 8 字节的定长
   假设，只要求十六进制位数是偶数且不超过 8 字节。 */

static uchar
arb_decode_prefix( char const * hex,
                   char const * val,
                   char const * flag,
                   uchar *      pfx ) {
  ulong hex_len = strlen( hex );
  if( FD_UNLIKELY( !hex_len || (hex_len & 1UL) || hex_len>2UL*FD_ARBFILTER_PFX_SZ_MAX ) )
    FD_LOG_ERR(( "%s: `%s` prefix must be 1..%lu bytes written as an even number of hex digits",
                 flag, val, FD_ARBFILTER_PFX_SZ_MAX ));

  for( ulong i=0UL; i<FD_ARBFILTER_PFX_SZ_MAX; i++ ) pfx[ i ] = 0U;
  ulong byte_cnt = hex_len/2UL;
  for( ulong i=0UL; i<byte_cnt; i++ ) {
    ulong hi = arb_hex_nibble( hex[ 2UL*i     ] );
    ulong lo = arb_hex_nibble( hex[ 2UL*i + 1UL ] );
    if( FD_UNLIKELY( hi==ULONG_MAX || lo==ULONG_MAX ) )
      FD_LOG_ERR(( "%s: `%s` prefix is not hexadecimal", flag, val ));
    pfx[ i ] = (uchar)( (hi<<4) | lo );
  }
  return (uchar)byte_cnt;
}

/* arb_decode_pubkey 解一个 `base58` 地址（不含任何后缀）。地址里出现 `:`
   说明调用方还在用旧的 `:tag` 写法：tag 已经随过滤结构一起删除，直接报错，
   不做静默忽略。 */

static void
arb_decode_pubkey( char const * val,
                   char const * flag,
                   uchar        out[ 32UL ] ) {
  ulong len = strlen( val );
  if( FD_UNLIKELY( len>=FD_BASE58_ENCODED_32_SZ || strchr( val, ':' ) ) )
    FD_LOG_ERR(( "%s: invalid base58 public key `%s`", flag, val ));
  if( FD_UNLIKELY( !fd_base58_decode_32( val, out ) ) )
    FD_LOG_ERR(( "%s: invalid base58 public key `%s`", flag, val ));
}

/* arb_decode_accounts 把 `--prog <addr>:<prefix>:<idx,idx,...>` 的账户下标列表
   解成一个 u64 位图：每个下标是一条指令内的账户序号（0..63，位图只有 64 位），
   重复下标只置一次。空列表、空元素、非十进制、越界一律报错——位图配错意味着
   要关注的账户被悄悄漏掉，不能靠猜。

   语义提醒：位图不做提交判据过滤。只读账户、执行期没被改动的账户，只要配在
   位图里就会被发布，读账户的一方自己决定怎么用。 */

static ulong
arb_decode_accounts( char const * list,
                     char const * val ) {
  if( FD_UNLIKELY( !*list ) )
    FD_LOG_ERR(( "--prog: `%s` has an empty account list after the second `:`", val ));

  ulong bitmap = 0UL;
  char const * p = list;
  for(;;) {
    if( FD_UNLIKELY( *p<'0' || *p>'9' ) )
      FD_LOG_ERR(( "--prog: `%s` account list must be comma separated decimals", val ));
    ulong idx = 0UL;
    while( *p>='0' && *p<='9' ) {
      idx = idx*10UL + (ulong)( *p-'0' );
      if( FD_UNLIKELY( idx>=64UL ) )
        FD_LOG_ERR(( "--prog: `%s` account index `%lu` is out of range 0..63", val, idx ));
      p++;
    }
    bitmap |= 1UL<<idx;
    if( !*p ) break;
    if( FD_UNLIKELY( *p!=',' ) )
      FD_LOG_ERR(( "--prog: `%s` account list must be comma separated decimals", val ));
    p++;
    if( FD_UNLIKELY( !*p ) )
      FD_LOG_ERR(( "--prog: `%s` has an empty account index", val ));
  }
  return bitmap;
}

static void
arb_filter_set( args_t *   args,
                config_t * config ) {
  if( FD_UNLIKELY( !args->arb.prog_cnt && !args->arb.acct_cnt ) )
    FD_LOG_ERR(( "filter-set requires at least one --prog or --acct" ));

  /* 命令行只记字符串指针，解码与校验在这里做：任何一条非法，两张表都还
     没动。 */

  uchar (*acct_keys)[ 32UL ] = NULL;
  if( args->arb.acct_cnt ) {
    acct_keys = (uchar (*)[32UL])malloc( args->arb.acct_cnt*32UL );
    if( FD_UNLIKELY( !acct_keys ) ) FD_LOG_ERR(( "out of memory" ));
    for( ulong i=0UL; i<args->arb.acct_cnt; i++ )
      arb_decode_pubkey( args->arb.acct[ i ], "--acct", acct_keys[ i ] );
  }

  fd_arbfilter_prog_ent_t * prog      = NULL;
  ulong                     prog_cnt  = 0UL;
  if( args->arb.prog_cnt ) {
    prog = (fd_arbfilter_prog_ent_t *)calloc( args->arb.prog_cnt, sizeof(fd_arbfilter_prog_ent_t) );
    if( FD_UNLIKELY( !prog ) ) FD_LOG_ERR(( "out of memory" ));

    /* 参数形状：<base58>:<hex-prefix>[:<idx,idx,...>]。同一个程序可以重复出现
       来挂多条规则（不同指令或不同的账户集合）；每个程序至少一条。账户列表
       省略时位图全 0——那条规则命中后没有账户可发布，只能当统计用。 */
    for( ulong i=0UL; i<args->arb.prog_cnt; i++ ) {
      char const * val = args->arb.prog[ i ];

      char const * c1 = strchr( val, ':' );
      if( FD_UNLIKELY( !c1 ) )
        FD_LOG_ERR(( "--prog: `%s` needs an instruction prefix, e.g. <address>:07:0,1,2", val ));
      char const * c2 = strchr( c1+1, ':' );
      if( FD_UNLIKELY( c2 && strchr( c2+1, ':' ) ) )
        FD_LOG_ERR(( "--prog: `%s` has more than two `:` separators", val ));

      /* 公钥：两个冒号之前的那一段。 */
      ulong key_len = (ulong)( c1-val );
      if( FD_UNLIKELY( key_len>=FD_BASE58_ENCODED_32_SZ ) )
        FD_LOG_ERR(( "--prog: invalid base58 public key `%s`", val ));
      char encoded[ FD_BASE58_ENCODED_32_SZ ];
      memcpy( encoded, val, key_len );
      encoded[ key_len ] = '\0';

      uchar key[ 32UL ];
      if( FD_UNLIKELY( !fd_base58_decode_32( encoded, key ) ) )
        FD_LOG_ERR(( "--prog: invalid base58 public key `%s`", val ));

      /* 轨迹只记链上三方程序的指令。三类程序永远进不了轨迹，这里直接拒绝，
         免得配出一条静默永不命中的规则。 */
      if( FD_UNLIKELY( fd_executor_pubkey_is_native_builtin( (fd_pubkey_t const *)key ) ||
                       fd_pubkey_is_native_runtime_program( (fd_pubkey_t const *)key ) ) )
        FD_LOG_ERR(( "--prog: `%s` is a native program (system, compute budget, vote, stake, "
                     "config, feature, loader, address lookup table, zk-elgamal, sysvar); its "
                     "instructions are not traced. Watch the accounts it touches with --acct "
                     "instead", val ));
      if( FD_UNLIKELY( fd_executor_lookup_native_precompile_program( (fd_pubkey_t const *)key ) ) )
        FD_LOG_ERR(( "--prog: `%s` is a signature precompile; its instructions are not traced. "
                     "Watch the accounts it touches with --acct instead", val ));
      if( FD_UNLIKELY( fd_pubkey_is_public_program( (fd_pubkey_t const *)key ) ) )
        FD_LOG_ERR(( "--prog: `%s` is an official SPL program (token, token-2022, associated token "
                     "account, memo); its instructions are not traced. Watch the accounts it "
                     "touches with --acct instead", val ));

      ulong slot = prog_cnt;
      for( ulong j=0UL; j<prog_cnt; j++ )
        if( FD_UNLIKELY( !memcmp( prog[ j ].key, key, 32UL ) ) ) { slot = j; break; }
      if( FD_UNLIKELY( slot==prog_cnt ) ) {
        if( FD_UNLIKELY( prog_cnt>=FD_ARBFILTER_PROG_ENTRY_MAX ) )
          FD_LOG_ERR(( "--prog accepts at most %lu distinct programs", FD_ARBFILTER_PROG_ENTRY_MAX ));
        memcpy( prog[ slot ].key, key, 32UL );
        prog_cnt++;
      }

      if( FD_UNLIKELY( (ulong)prog[ slot ].pfx_cnt>=FD_ARBFILTER_PFX_PER_PROG_MAX ) )
        FD_LOG_ERR(( "--prog: `%s` has more than %lu rules per program", val, FD_ARBFILTER_PFX_PER_PROG_MAX ));

      /* 指令前缀：两个冒号之间（或到行尾）的那一段十六进制。 */
      ulong hex_len = c2 ? (ulong)( c2-c1-1 ) : strlen( c1+1 );
      if( FD_UNLIKELY( !hex_len ) )
        FD_LOG_ERR(( "--prog: `%s` has an empty instruction prefix", val ));
      if( FD_UNLIKELY( hex_len>2UL*FD_ARBFILTER_PFX_SZ_MAX ) )
        FD_LOG_ERR(( "--prog: `%s` prefix must be 1..%lu bytes", val, FD_ARBFILTER_PFX_SZ_MAX ));
      char hex[ 2UL*FD_ARBFILTER_PFX_SZ_MAX + 1UL ];
      memcpy( hex, c1+1, hex_len );
      hex[ hex_len ] = '\0';

      ulong   rule = (ulong)prog[ slot ].pfx_cnt;
      uchar * pfx  = prog[ slot ].pfx_data[ rule ];
      prog[ slot ].pfx_len   [ rule ] = arb_decode_prefix( hex, val, "--prog", pfx );
      prog[ slot ].pfx_bitmap[ rule ] = c2 ? arb_decode_accounts( c2+1, val ) : 0UL;
      prog[ slot ].pfx_cnt++;
    }
  }

  fd_arbfilter_shmem_t * filter = arb_join_filter( config, FD_SHMEM_JOIN_MODE_READ_WRITE );

  /* 两张表各自独立：只替换调用方给出的那张，另一张保持原样，这样配置
     程序 id 与配置热账户互不干扰。exec tile 可以在替换期间继续匹配，
     读到写入中的表时按未命中处理。 */
  if( args->arb.prog_cnt ) {
    if( FD_UNLIKELY( fd_arbfilter_prog_set( filter, prog_cnt, prog ) ) )
      FD_LOG_ERR(( "failed to install %lu program entries", prog_cnt ));
  }
  if( args->arb.acct_cnt ) {
    if( FD_UNLIKELY( fd_arbfilter_acct_set( filter, args->arb.acct_cnt, (uchar const (*)[32UL])acct_keys ) ) )
      FD_LOG_ERR(( "failed to install %lu hot accounts", args->arb.acct_cnt ));
  }

  printf( "version   %lu\n", filter->version );
  printf( "programs  %lu / %lu entries, prefixes %lu / %lu\n",
          filter->prog_cnt, FD_ARBFILTER_PROG_ENTRY_MAX,
          filter->pfx_cnt,  FD_ARBFILTER_PFX_MAX );
  printf( "accounts  %lu / %lu entries\n", filter->acct_cnt, FD_ARBFILTER_ACCT_ENTRY_MAX );

  free( prog );
  free( acct_keys );
}

/* arb_print_prefix 打印数据区的前 64 字节十六进制，便于人工确认账户内容
   是否为预期的那一类账户。 */

static void
arb_print_prefix( uchar const * data,
                  ulong         data_len ) {
  ulong prefix = fd_ulong_min( data_len, 64UL );
  printf( "data      %lu bytes, prefix:", data_len );
  for( ulong i=0UL; i<prefix; i++ ) printf( " %02x", data[ i ] );
  if( prefix<data_len ) printf( " ..." );
  printf( "\n" );
}

/* arb_accdb_ro_t 收集一次只读 accdb 映射所需的全部资源。`arb account` 与
   `arb watch` 都用这一套映射读账户，创建与释放因此收在两个函数里共享。

   accdb 数据区与索引区按只读方式映射，唯一的可写映射是本进程独占的
   epoch fseq：读取期间把当前 epoch 发布进去，accdb tile 的压缩扫描据此
   推迟回收分区。 */

typedef struct {
  fd_accdb_t *       accdb;
  fd_accdb_shmem_t * shmem;      /* 根 fork 的编号要从共享内存对象读 */
  void *             data;       /* 账户数据缓冲，容量 FD_RUNTIME_ACC_SZ_MAX */
  void *             join_alloc; /* 只读 join 状态，退出前释放 */
  void *             data_alloc;
  int                fd_ro;
} arb_accdb_ro_t;

static arb_accdb_ro_t
arb_accdb_join( config_t * config ) {
  fd_topo_t * topo = &config->topo;

  ulong epoch_obj_id = fd_pod_query_ulong( topo->props, "accdb_epoch.arb", ULONG_MAX );
  if( FD_UNLIKELY( epoch_obj_id==ULONG_MAX ) )
    FD_LOG_ERR(( "accdb epoch fseq `accdb_epoch.arb` not found in the topology properties" ));
  ulong accdb_obj_id = fd_pod_query_ulong( topo->props, "accdb", ULONG_MAX );
  if( FD_UNLIKELY( accdb_obj_id==ULONG_MAX ) )
    FD_LOG_ERR(( "accdb object not found in the topology properties" ));

  /* epoch 槽必须映射成可写：它是只读 joiner 向 accdb tile 发布读取序号
     的唯一通道。它所在的 metric 工作区因此按读写映射，其余按只读。 */
  ulong metric_wksp_id = fd_topo_find_wksp( topo, "metric" );
  if( FD_UNLIKELY( metric_wksp_id==ULONG_MAX ) )
    FD_LOG_ERR(( "workspace `metric` not found in the topology" ));
  fd_topo_join_workspace( topo, &topo->workspaces[ metric_wksp_id ], FD_SHMEM_JOIN_MODE_READ_WRITE, FD_TOPO_CORE_DUMP_LEVEL_DISABLED );

  ulong accdb_wksp_id = fd_topo_find_wksp( topo, "accdb_data" );
  if( FD_UNLIKELY( accdb_wksp_id==ULONG_MAX ) )
    FD_LOG_ERR(( "workspace `accdb_data` not found in the topology" ));
  fd_topo_join_workspace( topo, &topo->workspaces[ accdb_wksp_id ], FD_SHMEM_JOIN_MODE_READ_ONLY, FD_TOPO_CORE_DUMP_LEVEL_DISABLED );

  ulong * epoch_slot = fd_fseq_join( fd_topo_obj_laddr( topo, epoch_obj_id ) );
  if( FD_UNLIKELY( !epoch_slot ) ) FD_LOG_ERR(( "failed to join the accdb epoch fseq" ));

  fd_accdb_shmem_t * shmem_ro = fd_accdb_shmem_join( fd_topo_obj_laddr( topo, accdb_obj_id ) );
  if( FD_UNLIKELY( !shmem_ro ) )
    FD_LOG_ERR(( "failed to join the accdb shmem, the running validator is probably using an "
                 "incompatible version of this binary" ));

  int fd_ro = open( config->paths.accounts, O_RDONLY );
  if( FD_UNLIKELY( -1==fd_ro ) )
    FD_LOG_ERR(( "open(%s) failed (%i-%s)", config->paths.accounts, errno, fd_io_strerror( errno ) ));

  /* 只读 join 状态与账户数据缓冲各分配一次，退出前释放。对齐由
     fd_accdb_align 决定，因此多分配一份对齐余量再手工上取整。 */
  ulong  join_align  = fd_accdb_align();
  ulong  join_sz     = fd_accdb_footprint( shmem_ro->max_live_slots, 0 );
  void * join_alloc  = malloc( join_sz+join_align );
  void * data_alloc  = malloc( FD_RUNTIME_ACC_SZ_MAX );
  if( FD_UNLIKELY( !join_alloc || !data_alloc ) ) FD_LOG_ERR(( "out of memory" ));
  void * join_laddr = (void *)fd_ulong_align_up( (ulong)join_alloc, join_align );

  fd_accdb_t * accdb = fd_accdb_join_readonly( join_laddr, shmem_ro, epoch_slot, fd_ro );
  if( FD_UNLIKELY( !accdb ) ) FD_LOG_ERR(( "fd_accdb_join_readonly failed" ));

  return (arb_accdb_ro_t){
    .accdb      = accdb,
    .shmem      = shmem_ro,
    .data       = data_alloc,
    .join_alloc = join_alloc,
    .data_alloc = data_alloc,
    .fd_ro      = fd_ro };
}

static void
arb_accdb_leave( config_t *       config,
                 arb_accdb_ro_t * ro ) {
  free( ro->data_alloc );
  free( ro->join_alloc );
  ro->accdb      = NULL;
  ro->shmem      = NULL;
  ro->data       = NULL;
  ro->join_alloc = NULL;
  ro->data_alloc = NULL;
  if( FD_UNLIKELY( close( ro->fd_ro ) ) ) FD_LOG_WARNING(( "close(%s) failed (%i-%s)", config->paths.accounts, errno, fd_io_strerror( errno ) ));
  ro->fd_ro = -1;
}

/* arb_layout 打印外部进程（crates/fd）接入本验证器所需的定位信息：对象在哪个
   工作区文件里、文件内的字节偏移、记录尺寸。crates/fd 按设计不解析拓扑，这些
   数字必须由验证器给出；否则调用方只能自己复刻一遍拓扑布局。

   输出是逐行的 key=value，字段顺序固定，便于脚本解析：

     filter   file=<wksp> offset=<n> size=<n>
     link     name=arb_notify kind_id=0 rec_sz=2800 mcache_file=.. mcache_offset=..
              dcache_file=.. dcache_offset=..
     txnref   name=txnref kind_id=0 rec_sz=32 mcache_file=.. mcache_offset=..
              dcache_file=.. dcache_offset=..
     txnlayout file=<wksp> offset=<n>
     banks    file=<wksp> offset=<n>
     accdb    file=<wksp> offset=<n>
     epoch    file=<wksp> offset=<n>
     accounts accounts_db=<path> */

static char const *
arb_wksp_file( config_t const * config,
               ulong            page_sz,
               char const *     app_name,
               char const *     wksp_name ) {
  static char path[ PATH_MAX ];
  char const * sub = page_sz==FD_SHMEM_GIGANTIC_PAGE_SZ ? "gigantic" : "huge";
  if( FD_UNLIKELY( !fd_cstr_printf_check( path, sizeof(path), NULL, "%s/.%s/%s_%s.wksp",
                                          config->hugetlbfs.mount_path, sub, app_name, wksp_name ) ) )
    FD_LOG_ERR(( "workspace path is too long" ));
  return path;
}

static ulong
arb_obj_id( fd_topo_t *  topo,
            char const * key ) {
  ulong obj_id = fd_pod_query_ulong( topo->props, key, ULONG_MAX );
  if( FD_UNLIKELY( obj_id==ULONG_MAX ) ) FD_LOG_ERR(( "object `%s` not found in the topology properties", key ));
  return obj_id;
}

static void
arb_layout_obj( config_t const * config,
                fd_topo_t *      topo,
                char const *     tag,
                char const *     key ) {
  ulong obj_id = arb_obj_id( topo, key );
  fd_topo_obj_t const * obj  = &topo->objs[ obj_id ];
  fd_topo_wksp_t const * wksp = &topo->workspaces[ obj->wksp_id ];
  printf( "%-8s file=%s offset=%lu\n",
          tag,
          arb_wksp_file( config, wksp->page_sz, topo->app_name, wksp->name ),
          obj->offset );
}

static void
arb_layout( config_t * config ) {
  fd_topo_t * topo = &config->topo;

  arb_layout_obj( config, topo, "filter", "arbfilter" );
  printf( "filter   size=%lu\n", (ulong)sizeof(fd_arbfilter_shmem_t) );

  char const * link_names[ 2 ] = { FD_ARBNOTIFY_LINK_LE, FD_ARBNOTIFY_LINK_RP };
  for( ulong i=0UL; i<2UL; i++ ) {
    char const * name = link_names[ i ];

    char key[ 64 ];
    FD_TEST( fd_cstr_printf_check( key, sizeof(key), NULL, "%s.cnt", name ) );
    ulong cnt    = fd_pod_query_ulong( topo->props, key, 0UL );
    FD_TEST( fd_cstr_printf_check( key, sizeof(key), NULL, "%s.rec_sz", name ) );
    ulong rec_sz = fd_pod_query_ulong( topo->props, key, ULONG_MAX );
    if( FD_UNLIKELY( rec_sz==ULONG_MAX ) ) FD_LOG_ERR(( "props `%s.rec_sz` not found, the running validator was built without arbfilter", name ));

    for( ulong kind_id=0UL; kind_id<cnt; kind_id++ ) {
      char mcache_key[ 64 ];
      char dcache_key[ 64 ];
      FD_TEST( fd_cstr_printf_check( mcache_key, sizeof(mcache_key), NULL, "%s.%lu.mcache", name, kind_id ) );
      FD_TEST( fd_cstr_printf_check( dcache_key, sizeof(dcache_key), NULL, "%s.%lu.dcache", name, kind_id ) );

      ulong mcache_obj_id = arb_obj_id( topo, mcache_key );
      ulong dcache_obj_id = arb_obj_id( topo, dcache_key );
      fd_topo_obj_t const * mcache_obj = &topo->objs[ mcache_obj_id ];
      fd_topo_obj_t const * dcache_obj = &topo->objs[ dcache_obj_id ];
      fd_topo_wksp_t const * mcache_wksp = &topo->workspaces[ mcache_obj->wksp_id ];
      fd_topo_wksp_t const * dcache_wksp = &topo->workspaces[ dcache_obj->wksp_id ];

      printf( "link     name=%s kind_id=%lu rec_sz=%lu mcache_file=%s mcache_offset=%lu "
              "dcache_file=%s dcache_offset=%lu\n",
              name, kind_id, rec_sz,
              arb_wksp_file( config, mcache_wksp->page_sz, topo->app_name, mcache_wksp->name ),
              mcache_obj->offset,
              arb_wksp_file( config, dcache_wksp->page_sz, topo->app_name, dcache_wksp->name ),
              dcache_obj->offset );
    }
  }

  /* txnref 环用独立行前缀：crates/fd 的实机用例把所有 `link` 行都当作通知环
     交给 Subscriber::open，rec_sz=32 会当场失败。字节本体不在环上，读者按
     txnlayout 找到交易池。 */
  {
    char key[ 64 ];
    FD_TEST( fd_cstr_printf_check( key, sizeof(key), NULL, "txnref.cnt" ) );
    ulong cnt    = fd_pod_query_ulong( topo->props, key, 1UL );
    FD_TEST( fd_cstr_printf_check( key, sizeof(key), NULL, "txnref.rec_sz" ) );
    ulong rec_sz = fd_pod_query_ulong( topo->props, key, ULONG_MAX );
    if( FD_UNLIKELY( rec_sz==ULONG_MAX ) ) FD_LOG_ERR(( "props `txnref.rec_sz` not found, the running validator was built without the txnref ring" ));
    for( ulong kind_id=0UL; kind_id<cnt; kind_id++ ) {
      char mcache_key[ 64 ];
      char dcache_key[ 64 ];
      FD_TEST( fd_cstr_printf_check( mcache_key, sizeof(mcache_key), NULL, "txnref.%lu.mcache", kind_id ) );
      FD_TEST( fd_cstr_printf_check( dcache_key, sizeof(dcache_key), NULL, "txnref.%lu.dcache", kind_id ) );
      ulong mcache_obj_id = arb_obj_id( topo, mcache_key );
      ulong dcache_obj_id = arb_obj_id( topo, dcache_key );
      fd_topo_obj_t const * mcache_obj = &topo->objs[ mcache_obj_id ];
      fd_topo_obj_t const * dcache_obj = &topo->objs[ dcache_obj_id ];
      fd_topo_wksp_t const * mcache_wksp = &topo->workspaces[ mcache_obj->wksp_id ];
      fd_topo_wksp_t const * dcache_wksp = &topo->workspaces[ dcache_obj->wksp_id ];
      printf( "txnref   name=txnref kind_id=%lu rec_sz=%lu mcache_file=%s mcache_offset=%lu "
              "dcache_file=%s dcache_offset=%lu\n",
              kind_id, rec_sz,
              arb_wksp_file( config, mcache_wksp->page_sz, topo->app_name, mcache_wksp->name ),
              mcache_obj->offset,
              arb_wksp_file( config, dcache_wksp->page_sz, topo->app_name, dcache_wksp->name ),
              dcache_obj->offset );
    }
  }
  arb_layout_obj( config, topo, "txnlayout", "replay_layout" );

  arb_layout_obj( config, topo, "banks", "banks" );

  arb_layout_obj( config, topo, "accdb", "accdb" );
  arb_layout_obj( config, topo, "epoch", "accdb_epoch.arb" );
  printf( "accounts accounts_db=%s\n", config->paths.accounts );
}

static void
arb_account( args_t *   args,
             config_t * config ) {
  uchar pubkey[ 32UL ];
  if( FD_UNLIKELY( !args->arb.pubkey ) )
    FD_LOG_ERR(( "account requires a base58 account address" ));
  if( FD_UNLIKELY( !fd_base58_decode_32( args->arb.pubkey, pubkey ) ) )
    FD_LOG_ERR(( "invalid base58 account address `%s`", args->arb.pubkey ));

  arb_accdb_ro_t ro = arb_accdb_join( config );

  /* 只读当前根 fork：它的内容已经根化、不会再被回滚。fork 池里的槽号会
     被回收复用，所以不能随便挑一个号去读。 */
  fd_accdb_fork_id_t fork_id = ro.shmem->root_fork_id;

  uchar owner[ 32UL ];
  ulong lamports   = 0UL;
  ulong data_len   = 0UL;
  int   executable = 0;
  int   res = fd_accdb_read_one_nocache( ro.accdb, fork_id, pubkey, &lamports, &executable, owner, ro.data, &data_len );

  if( FD_UNLIKELY( res==FD_ACCDB_READ_ONE_NOCACHE_MISS ) ) {
    FD_BASE58_ENCODE_32_BYTES( pubkey, pubkey_b58 );
    printf( "account      %s\n", pubkey_b58 );
    printf( "fork         %u\n", (uint)fork_id.val );
    printf( "not found\n" );
  } else {
    FD_BASE58_ENCODE_32_BYTES( pubkey, pubkey_b58 );
    FD_BASE58_ENCODE_32_BYTES( owner,  owner_b58  );
    printf( "account      %s\n", pubkey_b58 );
    printf( "fork         %u\n", (uint)fork_id.val );
    printf( "lamports     %lu\n", lamports );
    printf( "owner        %s\n", owner_b58 );
    printf( "executable   %s\n", executable ? "true" : "false" );
    printf( "source       %s\n", res==FD_ACCDB_READ_ONE_NOCACHE_CACHE ? "cache" : "disk" );
    arb_print_prefix( ro.data, data_len );
  }

  arb_accdb_leave( config, &ro );
}

/* arb_blockhash 读根 bank 的 recent blockhash：外部消费端要拿它组交易，根 fork
   上读到的账户状态与这条 blockhash 属于同一个快照。读法与 crates/fd 的
   `bank::BanksReadonly::root` 相同，两边的结果可以互相对照。 */

static void
arb_blockhash( config_t * config ) {
  fd_topo_t * topo = &config->topo;

  ulong obj_id = arb_obj_id( topo, "banks" );
  fd_topo_obj_t const * obj = &topo->objs[ obj_id ];
  fd_topo_join_workspace( topo, &topo->workspaces[ obj->wksp_id ],
                          FD_SHMEM_JOIN_MODE_READ_ONLY, FD_TOPO_CORE_DUMP_LEVEL_DISABLED );

  fd_bank_ro_ffi_t * banks = fd_bank_ro_ffi_join( fd_topo_obj_laddr( topo, obj_id ) );
  if( FD_UNLIKELY( !banks ) )
    FD_LOG_ERR(( "failed to join the banks object, the running validator is probably using an "
                 "incompatible version of this binary" ));

  uchar  blockhash[ 32UL ];
  ulong  slot         = 0UL;
  ulong  block_height = 0UL;
  ushort fork_id      = 0U;
  int res = fd_bank_ro_ffi_root( banks, blockhash, &slot, &block_height, &fork_id );
  if( FD_UNLIKELY( res==FD_BANK_RO_FFI_BUSY ) )
    FD_LOG_ERR(( "the root bank kept advancing while reading, retry" ));
  if( FD_UNLIKELY( res==FD_BANK_RO_FFI_EMPTY ) )
    FD_LOG_ERR(( "the root bank's blockhash queue is empty, no blockhash to return yet" ));
  if( FD_UNLIKELY( res!=FD_BANK_RO_FFI_OK ) )
    FD_LOG_ERR(( "no root bank yet (banks not initialized)" ));

  FD_BASE58_ENCODE_32_BYTES( blockhash, blockhash_b58 );
  printf( "blockhash         %s\n", blockhash_b58 );
  printf( "slot              %lu\n", slot );
  printf( "block_height      %lu\n", block_height );
  printf( "last_valid_height %lu\n", block_height+FD_BANK_RO_FFI_MAX_PROCESSING_AGE );
  printf( "fork              %u\n", (uint)fork_id );

  fd_bank_ro_ffi_leave( banks );
}

/* arb watch 是命中通知环的参考实现：它裸消费 `arb_notify` /
   `arb_notify_rp`，用记录里的 key 从 accdb 只读映射读账户，每个 key 打一
   行。环没有消费者、也就没有流控，生产者不等本程序：落后时只能按 mcache
   里还留着的序号跳号，丢掉陈旧记录，因此每个环各自维护本进程内的序号。

   --limit <n> 收到 n 条记录后退出（便于脚本验收），--keys-only 只打 key
   与命中信息、不读账户数据。这两个选项只对本子命令有意义，因此留在本文件
   而不进 fd_action.h 的 args_t。 */

static ulong arb_watch_limit     = 0UL; /* 0 表示不限条数 */
static int   arb_watch_keys_only = 0;

#define ARB_WATCH_RING_MAX   (32UL)
#define ARB_WATCH_POLL_NANOS (200000L)

typedef struct {
  char const *           link_name;
  ulong                  kind_id;
  fd_frag_meta_t const * mcache;
  ulong                  depth;
  void const *           chunk0;  /* 记录所在工作区的首地址 */
  ulong                  seq;     /* 本进程内下一个要读的序号 */
  ulong                  skipped; /* 因为落后被覆盖掉的记录条数 */
} arb_watch_ring_t;

/* arb_watch_check_rec_sz 用 props 里记录的记录尺寸校验本进程编译进来的
   fd_arbnotify_t：记录是定长裸布局，尺寸不符说明 `arb` 与运行中的验证器来自
   不同的构建，此时字段偏移与 key 容量都不可信，禁止按自己的布局硬解记录。 */

static void
arb_watch_check_rec_sz( fd_topo_t *  topo,
                        char const * link_name ) {
  ulong rec_sz = fd_pod_queryf_ulong( topo->props, ULONG_MAX, "%s.rec_sz", link_name );
  if( FD_UNLIKELY( rec_sz==ULONG_MAX ) )
    FD_LOG_ERR(( "`%s.rec_sz` not found in the topology properties, the running validator was built "
                 "before hit records carried a layout size; rebuild `%s` from the same source tree",
                 link_name, FD_BINARY_NAME ));
  if( FD_UNLIKELY( rec_sz!=sizeof(fd_arbnotify_t) ) )
    FD_LOG_ERR(( "`%s` records are %lu bytes in the running validator but %lu bytes in this binary: "
                 "incompatible versions, rebuild `%s` from the same source tree as the validator",
                 link_name, rec_sz, (ulong)sizeof(fd_arbnotify_t), FD_BINARY_NAME ));
}

/* arb_watch_ring_add 按拓扑 props 里的对象 id 把一条 link 的全部实例（每个
   执行 tile 一条）加进 rings。 */

static void
arb_watch_ring_add( fd_topo_t *        topo,
                    char const *       link_name,
                    arb_watch_ring_t * rings,
                    ulong *            ring_cnt,
                    ulong              ring_cap ) {
  ulong cnt = fd_pod_queryf_ulong( topo->props, ULONG_MAX, "%s.cnt", link_name );
  if( FD_UNLIKELY( cnt==ULONG_MAX ) )
    FD_LOG_ERR(( "link `%s` not found in the topology properties", link_name ));
  if( FD_UNLIKELY( cnt + *ring_cnt > ring_cap ) )
    FD_LOG_ERR(( "too many `%s` links (%lu)", link_name, cnt ));

  for( ulong i=0UL; i<cnt; i++ ) {
    ulong mcache_obj_id = fd_pod_queryf_ulong( topo->props, ULONG_MAX, "%s.%lu.mcache", link_name, i );
    ulong dcache_obj_id = fd_pod_queryf_ulong( topo->props, ULONG_MAX, "%s.%lu.dcache", link_name, i );
    if( FD_UNLIKELY( mcache_obj_id==ULONG_MAX || dcache_obj_id==ULONG_MAX ) )
      FD_LOG_ERR(( "link `%s`:%lu objects not found in the topology properties", link_name, i ));

    fd_frag_meta_t const * mcache = fd_mcache_join( fd_topo_obj_laddr( topo, mcache_obj_id ) );
    if( FD_UNLIKELY( !mcache ) ) FD_LOG_ERR(( "failed to join `%s`:%lu mcache", link_name, i ));
    if( FD_UNLIKELY( !fd_dcache_join( fd_topo_obj_laddr( topo, dcache_obj_id ) ) ) )
      FD_LOG_ERR(( "failed to join `%s`:%lu dcache", link_name, i ));

    arb_watch_ring_t * ring = &rings[ *ring_cnt ];
    ring->link_name = link_name;
    ring->kind_id   = i;
    ring->mcache    = mcache;
    ring->depth     = fd_mcache_depth( mcache );
    ring->chunk0    = (void const *)fd_topo_obj_wksp_base( topo, dcache_obj_id );

    /* 序号从生产者已发布位置的下界起算：更早的记录可能已经被覆盖。 */
    ring->seq     = fd_mcache_seq_query( fd_mcache_seq_laddr_const( mcache ) );
    ring->skipped = 0UL;
    (*ring_cnt)++;
  }
}

/* arb_watch_rule_txt 把实例的规则归属打成文本：none 表示来自热账户表。 */

static void
arb_watch_rule_txt( char  txt[ static 16UL ],
                    ulong rule_idx ) {
  if( rule_idx==(ulong)FD_ARBFILTER_KEY_RULE_NONE ) fd_cstr_printf( txt, 16UL, NULL, "none" );
  else                                             fd_cstr_printf( txt, 16UL, NULL, "%lu", rule_idx );
}

/* arb_watch_print 打印一条实例里的第 at 个账户；--keys-only 时不读账户数据。
   账户从记录自带的 fork 读，因此读到的是那笔交易执行时看到的那条链上的账户。 */

static void
arb_watch_print( arb_accdb_ro_t *       ro,
                 fd_arbnotify_t const * rec,
                 fd_arbfilter_hit_t const * hit,
                 ulong                  idx_off,
                 ulong                  hit_idx,
                 ulong                  at ) {
  /* 引用表的字节来自共享内存、上限 255，而账户表只有 key_cnt 格：最后一跳必须
     自己截断（与 crates/fd 的 `table.get()` 同口径），否则异构建的记录会让这里
     读到记录之外。 */
  ulong key_idx = (ulong)rec->indices[ idx_off + at ];
  ulong key_cnt = fd_ulong_min( (ulong)rec->key_cnt, (ulong)FD_ARBNOTIFY_KEY_MAX );
  if( FD_UNLIKELY( key_idx>=key_cnt ) ) {
    printf( "  account slot=%lu order=%lu bank=%lu fork=%u bits=0x%x hit=%lu key=<index %lu out of %lu>\n",
            rec->slot, rec->order_key, rec->bank_seq, (uint)rec->accdb_fork_id,
            (uint)rec->matched, hit_idx, key_idx, key_cnt );
    return;
  }
  FD_BASE58_ENCODE_32_BYTES( rec->keys[ key_idx ], key_b58 );
  /* 归属：rule 下标指向同一行打印的 rules=，none 表示来自热账户表。 */
  char rule_txt[ 16UL ];
  arb_watch_rule_txt( rule_txt, (ulong)hit->rule_idx );
  printf( "  account slot=%lu order=%lu bank=%lu fork=%u bits=0x%x hit=%lu rule=%s key=%s",
          rec->slot, rec->order_key, rec->bank_seq, (uint)rec->accdb_fork_id,
          (uint)rec->matched, hit_idx, rule_txt, key_b58 );
  if( arb_watch_keys_only ) { printf( "\n" ); return; }

  fd_accdb_fork_id_t fork_id = { .val = rec->accdb_fork_id };

  uchar owner[ 32UL ];
  ulong lamports   = 0UL;
  ulong data_len   = 0UL;
  int   executable = 0;
  int   res = fd_accdb_read_one_nocache( ro->accdb, fork_id, rec->keys[ key_idx ],
                                         &lamports, &executable, owner, ro->data, &data_len );
  if( FD_UNLIKELY( res==FD_ACCDB_READ_ONE_NOCACHE_MISS ) ) {
    printf( " miss\n" );
    return;
  }

  FD_BASE58_ENCODE_32_BYTES( owner, owner_b58 );
  printf( " lamports=%lu owner=%s datalen=%lu src=%s\n",
          lamports, owner_b58, data_len,
          res==FD_ACCDB_READ_ONE_NOCACHE_CACHE ? "cache" : "db" );
}

static void
arb_watch( config_t * config ) {
  fd_topo_t * topo = &config->topo;

  /* 过滤器与两条环都在 `arbfilter` 工作区：映射一次就够，顺带确认对象
     布局来自运行中的验证器。 */
  (void)arb_join_filter( config, FD_SHMEM_JOIN_MODE_READ_ONLY );

  /* 解读记录之前必须确认两边的记录尺寸一致，禁止按本进程的布局硬解。 */
  arb_watch_check_rec_sz( topo, FD_ARBNOTIFY_LINK_LE );
  arb_watch_check_rec_sz( topo, FD_ARBNOTIFY_LINK_RP );

  arb_watch_ring_t rings[ ARB_WATCH_RING_MAX ];
  ulong ring_cnt = 0UL;
  arb_watch_ring_add( topo, FD_ARBNOTIFY_LINK_LE, rings, &ring_cnt, ARB_WATCH_RING_MAX );
  arb_watch_ring_add( topo, FD_ARBNOTIFY_LINK_RP, rings, &ring_cnt, ARB_WATCH_RING_MAX );
  if( FD_UNLIKELY( !ring_cnt ) )
    FD_LOG_ERR(( "no arb_notify / arb_notify_rp links in the topology, the running validator was built "
                 "before the hit notification rings existed" ));

  arb_accdb_ro_t ro = arb_accdb_join( config );

  ulong records    = 0UL;
  ulong unverified = 0UL;
  int   done       = 0;
  while( !done ) {
    int got = 0;
    for( ulong r=0UL; r<ring_cnt && !done; r++ ) {
      arb_watch_ring_t * ring = rings + r;
      for(;;) {
        ulong found = fd_mcache_query( ring->mcache, ring->depth, ring->seq );
        long  diff  = fd_seq_diff( found, ring->seq );
        if( FD_LIKELY( diff<0L ) ) break; /* 这条环还没有新记录 */

        if( FD_UNLIKELY( diff>0L ) ) { /* 落后：陈旧记录已被覆盖，跳号 */
          ring->skipped += (ulong)diff;
          ring->seq      = found;
        }

        /* 记录没有流控保护，元数据可能已被新记录覆盖：按当前读到的值取
           一条，不重试。 */
        fd_frag_meta_t const * meta  = ring->mcache + fd_mcache_line_idx( ring->seq, ring->depth );
        ulong                  chunk = meta->chunk;
        ring->seq = fd_seq_inc( ring->seq, 1UL );

        fd_arbnotify_t const * rec = fd_chunk_to_laddr_const( ring->chunk0, chunk );

        /* 记录带着生产者写下的 fork generation。当前 fork 池里该槽位的
           generation 与之不符时，fork 已被回收重用，记录指向的是另一个
           分支，必须丢弃而不是拿它去读账户。 */
        uint gen_now = fd_accdb_fork_gen( ro.accdb, (fd_accdb_fork_id_t){ .val = rec->accdb_fork_id } );
        if( FD_UNLIKELY( !gen_now || gen_now!=rec->accdb_generation ) ) { unverified++; continue; }

        /* 三张表的条数都来自共享内存：按记录容量截断，避免读到其它版本写下的
           越界条数。实例的索引段再按 idx_cnt 截断一次。 */
        ulong key_cnt = fd_ulong_min( (ulong)rec->key_cnt, (ulong)FD_ARBNOTIFY_KEY_MAX );
        ulong idx_cnt = fd_ulong_min( (ulong)rec->idx_cnt, (ulong)FD_ARBNOTIFY_IDX_MAX );
        ulong hit_cnt = fd_ulong_min( (ulong)rec->hit_cnt, (ulong)FD_ARBNOTIFY_HIT_MAX );

        /* 一条记录就是一笔交易的完整结果：先打一行头部（命中的位掩码、
           命中的 (程序, 指令前缀) 规则与规则条数），再逐个打印账户。

           规则为空说明这笔交易是靠热账户表命中的，没有程序与前缀；前缀打
           成十六进制，`any` 表示该程序没配前缀（任何指令都算命中）。 */
        ulong rule_cnt = fd_ulong_min( (ulong)rec->rule_cnt, (ulong)FD_ARBNOTIFY_RULE_MAX );
        printf( "slot=%lu order=%lu bank=%lu fork=%u bits=0x%x keys=%lu hits=%lu rules=",
                rec->slot, rec->order_key, rec->bank_seq,
                (uint)rec->accdb_fork_id, (uint)rec->matched, key_cnt, hit_cnt );
        if( FD_UNLIKELY( !rule_cnt ) ) printf( "none" );
        for( ulong r=0UL; r<rule_cnt; r++ ) {
          fd_arbfilter_rule_t const * rule = &rec->rules[ r ];
          FD_BASE58_ENCODE_32_BYTES( rule->program, prog_b58 );
          printf( "%s%s:", r ? "," : "", prog_b58 );
          if( FD_UNLIKELY( !rule->pfx_len ) ) { printf( "any" ); continue; }
          for( ulong b=0UL; b<(ulong)rule->pfx_len; b++ ) printf( "%02x", (uint)rule->pfx[ b ] );
        }
        if( FD_UNLIKELY( rec->flags & FD_ARBNOTIFY_FLAG_TRUNCATED ) ) printf( " truncated" );
        printf( "\n" );

        /* 逐条实例打印：每次命中指令一组账户，共享账户在同一个账户表里只出现
           一次。索引段越界时按有效区截断——记录可能来自别的构建。 */
        for( ulong h=0UL; h<hit_cnt; h++ ) {
          fd_arbfilter_hit_t const * hit = &rec->hits[ h ];
          ulong off = fd_ulong_min( (ulong)hit->idx_off, idx_cnt );
          ulong len = fd_ulong_min( (ulong)hit->idx_len, idx_cnt-off );
          char  rule_txt[ 16UL ];
          arb_watch_rule_txt( rule_txt, (ulong)hit->rule_idx );
          printf( "  hit=%lu rule=%s accounts=%lu\n", h, rule_txt, len );
          for( ulong a=0UL; a<len; a++ ) arb_watch_print( &ro, rec, hit, off, h, a );
        }
        records++;
        got = 1;

        if( arb_watch_limit && records>=arb_watch_limit ) { done = 1; break; }
      }
    }

    if( FD_LIKELY( !done && !got ) ) {
      struct timespec ts = { .tv_sec = 0L, .tv_nsec = ARB_WATCH_POLL_NANOS };
      nanosleep( &ts, NULL );
    }
  }

  ulong skipped = 0UL;
  for( ulong r=0UL; r<ring_cnt; r++ ) skipped += rings[ r ].skipped;
  FD_LOG_NOTICE(( "arb watch: records=%lu skipped=%lu unverified=%lu", records, skipped, unverified ));

  arb_accdb_leave( config, &ro );
}

static void
arb_cmd_fn( args_t *   args,
            config_t * config ) {
  if( FD_UNLIKELY( !args->arb.cmd ) ) {
    fd_action_help_print( &fd_action_arb );
    return;
  }

  /* 先接管运行中验证器发布的那份配置：拓扑里的对象偏移、工作区名字与
     accounts.db 路径都必须来自它，否则映射到的是另一份布局。 */
  fd_bootinfo_adopt  ( config );
  fd_bootinfo_check_layout( config );

  if     ( !strcmp( args->arb.cmd, "filter-dump" ) ) arb_filter_dump( config );
  else if( !strcmp( args->arb.cmd, "filter-set"  ) ) arb_filter_set ( args, config );
  else if( !strcmp( args->arb.cmd, "account"     ) ) arb_account    ( args, config );
  else if( !strcmp( args->arb.cmd, "blockhash"   ) ) arb_blockhash  ( config );
  else if( !strcmp( args->arb.cmd, "watch"       ) ) arb_watch      ( config );
  else if( !strcmp( args->arb.cmd, "layout"      ) ) arb_layout     ( config );
  else FD_LOG_ERR(( "unknown subcommand `%s`", args->arb.cmd ));
}

static void
arb_cmd_args( int *    pargc,
              char *** pargv,
              args_t * args ) {
  args->arb.cmd      = NULL;
  args->arb.pubkey   = NULL;
  args->arb.prog_cnt = 0UL;
  args->arb.acct_cnt = 0UL;

  arb_watch_limit     = 0UL;
  arb_watch_keys_only = 0;

  /* 位置参数按出现顺序取：先是子命令，`account` 再带一个 base58 地址。
     --prog 与 --acct 可重复，因此不能用 fd_env_strip_cmdline_* 剥离
     （它只保留最后一个值），这里自己扫一遍并压实 argv，剩下的未知参数
     留给 fd_main 报错。`--prog` 的 `base58:<hex-prefix>[:<idx,...>]` 与
     `--acct` 的 `base58` 只记指针，解码与校验由命令自己做。
     --limit 与 --keys-only 只属于 `watch`，同样在这里剥离。 */
  int new_argc = 0;
  for( int i=0; i<*pargc; i++ ) {
    char const * arg = (*pargv)[ i ];

    if( !strcmp( arg, "--prog" ) || !strcmp( arg, "--acct" ) ) {
      int is_prog = !strcmp( arg, "--prog" );
      if( FD_UNLIKELY( i+1>=*pargc ) ) FD_LOG_ERR(( "%s requires a base58 public key argument", arg ));

      char const * val = (*pargv)[ ++i ];
      ulong        cnt = is_prog ? args->arb.prog_cnt : args->arb.acct_cnt;
      ulong        max = is_prog ? FD_ACTION_ARB_PROG_MAX : FD_ACTION_ARB_ACCT_MAX;
      if( FD_UNLIKELY( cnt>=max ) ) FD_LOG_ERR(( "%s accepts at most %lu keys", arg, max ));

      if( is_prog ) { args->arb.prog[ cnt ] = val; args->arb.prog_cnt = cnt+1UL; }
      else          { args->arb.acct[ cnt ] = val; args->arb.acct_cnt = cnt+1UL; }
      continue;
    }

    if( !strcmp( arg, "--limit" ) ) {
      if( FD_UNLIKELY( i+1>=*pargc ) ) FD_LOG_ERR(( "--limit requires a record count" ));
      char const * val = (*pargv)[ ++i ];
      char *       end = NULL;
      ulong        cnt = strtoul( val, &end, 10 );
      if( FD_UNLIKELY( !end || *end || !cnt ) ) FD_LOG_ERR(( "--limit: invalid record count `%s`", val ));
      arb_watch_limit = cnt;
      continue;
    }
    if( !strcmp( arg, "--keys-only" ) ) { arb_watch_keys_only = 1; continue; }

    if( FD_UNLIKELY( !strncmp( arg, "--", 2UL ) ) ) { /* 未知选项，交给 fd_main 报错 */
      (*pargv)[ new_argc++ ] = (*pargv)[ i ];
      continue;
    }

    if     ( !args->arb.cmd    ) args->arb.cmd    = arg;
    else if( !args->arb.pubkey ) args->arb.pubkey = arg;
    else                         (*pargv)[ new_argc++ ] = (*pargv)[ i ]; /* 多余的位置参数 */
  }
  *pargc = new_argc;
  (*pargv)[ new_argc ] = NULL; /* argv 以 NULL 结尾 */
}

static void
arb_args_help( fd_action_help_t * help ) {
  fd_action_help_arg( help, "filter-dump", NULL, "Print the filter configuration and the exec tile counters" );
  fd_action_help_arg( help, "filter-set",  NULL, "Replace the program table (id + instruction prefixes) and/or the hot account table" );
  fd_action_help_arg( help, "account",     "<address>", "Read one account out of the running validator's accdb" );
  fd_action_help_arg( help, "blockhash",   NULL, "Read the root bank's recent blockhash and the accdb fork it belongs to" );
  fd_action_help_arg( help, "watch",       NULL, "Consume the arbitrage hit rings and read every published account" );
  fd_action_help_arg( help, "layout",      NULL, "Print the shared memory locations an external consumer needs (wksp file + object offset)" );
  fd_action_help_arg( help, "--prog", "<address>:<hex-prefix>[:<idx,...>]",
                     "Program, instruction prefix (1..8 hex bytes) and the instruction-account indexes to publish (repeatable, replaces the whole program table)" );
  fd_action_help_arg( help, "--acct", "<address>", "Hot account key to add to the filter (repeatable, replaces the whole table)" );
  fd_action_help_arg( help, "--limit", "<n>", "watch: stop after n records (default: run until killed)" );
  fd_action_help_arg( help, "--keys-only", NULL, "watch: print the hits without reading any account data" );
}

action_t fd_action_arb = {
  .name           = "arb",
  .args           = arb_cmd_args,
  .fn             = arb_cmd_fn,
  .require_config = 0, /* fd_bootinfo_adopt replaces config with the running validator's */
  .perm           = NULL,
  .description    = "Configure and inspect the arbitrage pre-filter",
  .detail         = "Attaches to a running validator's shared memory and operates on the arbfilter\n"
                    "object, which the exec tiles consult after executing each transaction:\n"
                    "\n"
                    "  filter-dump                   print the program table (id + instruction prefixes),\n"
                    "                                the hot accounts and the per-path counters\n"
                    "  filter-set --prog <a>:<hex>[:<i,j>]  replace the program table. Each --prog is\n"
                    "             --acct <a>         one rule: a program, an instruction prefix and the\n"
                    "                                instruction-account indexes to publish; repeat the\n"
                    "                                same program to attach more rules.\n"
                    "                                --acct replaces the hot account table (pool accounts)\n"
                    "  account <address>             print lamports, owner, executable and data of\n"
                    "                                one account at the current root fork\n"
                    "  blockhash                     print the root bank's recent blockhash, slot,\n"
                    "                                block height and the accdb fork it belongs to\n"
                    "  watch [--limit <n>] [--keys-only]\n"
                    "                                consume the arb_notify / arb_notify_rp rings and\n"
                    "                                read every published account out of the accdb\n"
                    "  layout                        print the wksp file and object offset of the\n"
                    "                                arbfilter, both hit rings, banks, accdb and its\n"
                    "                                epoch fseq, plus the accounts.db path, for an\n"
                    "                                external consumer (crates/fd) to map them\n"
                    "\n"
                    "A transaction hits when an executed instruction (outer or CPI) calls a watched\n"
                    "program with a matching instruction prefix. Rule hits publish the accounts the\n"
                    "rule's bitmap selects (bit i = the i-th account of that instruction, 0..63), so\n"
                    "a readonly or untouched account stays in the notice if it is configured. When no\n"
                    "rule matches, the hot account table is consulted and the notice carries every\n"
                    "account the transaction commits.\n"
                    "\n"
                    "An instruction prefix is the leading bytes of the instruction data, written as\n"
                    "hex (1..8 bytes, an even number of hex digits). The trailing account list is a\n"
                    "comma separated list of instruction-account indexes; omitting it selects no\n"
                    "account, which makes the rule statistics-only.\n"
                    "\n"
                    "Only on-chain third-party programs are traced. Rejected: native builtins\n"
                    "(system, compute budget, vote, stake, loader, zk-elgamal), signature\n"
                    "precompiles, and the official SPL programs (token, token-2022, associated\n"
                    "token account, memo). Watch the accounts they touch with --acct instead.\n"
                    "\n"
                    "filter-set takes effect immediately; exec tiles keep matching while the tables\n"
                    "are replaced.  filter-dump, account and blockhash read only.  watch is a\n"
                    "consumer of the hit rings: they have no in-validator consumer, so a slow\n"
                    "reader skips stale records instead of blocking the exec tiles.",
  .usage          = "arb <filter-dump|filter-set|account|blockhash|watch|layout> [OPTIONS]",
  .args_help      = arb_args_help,
};
