#include "fd_arbfilter.h"
#include "fd_arbnotify.h"

#include "../../flamenco/runtime/fd_runtime.h" /* fd_txn_instr_trace_t */

#include <string.h>
#include <time.h>
#if FD_HAS_THREADS
#include <pthread.h>
#endif

/* 本文件验证 arbfilter 的「程序 + 指令前缀」两张配置表、seqlock 序号与
   判定规则，以及命中通知记录的定长布局。所有用例共用一块从工作区分配的内存
   区域，每个用例自己 new 一遍把它格式化。 */

/* test_key 把序号 i 写成一个可辨认的 32 字节 key，末尾字节让相邻 i 的
   key 不同，避免探针链上出现意外重复。 */

static void
test_key( uchar *         key,
          ulong           i,
          uchar           salt ) {
  memset( key, 0, 32UL );
  key[ 0 ]  = (uchar)i;
  key[ 1 ]  = (uchar)(i>>8);
  key[ 2 ]  = salt;
  key[ 31 ] = (uchar)(i*salt+1UL);
}

/* test_check_version 断言序号处于稳定状态（偶数），并且比上一次观察到的
   序号大。写方每次替换配置表都应该让序号前进 2。 */

static ulong
test_check_version( fd_arbfilter_shmem_t const * f,
                    ulong                        prev ) {
  ulong ver = f->version;
  FD_TEST( !( ver & 1UL ) );    /* 稳定 */
  FD_TEST( ver>prev );          /* 单调递增 */
  FD_TEST( !( (ver-prev) & 1UL ) );
  return ver;
}

/* test_prog_ent / test_prog_ent_bm 拼一条程序表输入项：一条程序 id 加一条
   规则（前缀 + 账户位图）。每条规则都必须有前缀与位图，因此 len 必须 >=1；
   位图默认全 0（命中后没有账户可发布，只用于判定/规则用例）。 */

static void
test_prog_ent_bm( fd_arbfilter_prog_ent_t * ent,
                  uchar const *             key,
                  uchar                     len,
                  uchar const *             pfx,
                  ulong                     bitmap ) {
  memset( ent, 0, sizeof(*ent) );
  memcpy( ent->key, key, 32UL );
  FD_TEST( len>=1U && len<=FD_ARBFILTER_PFX_SZ_MAX );
  ent->pfx_cnt      = 1U;
  ent->pfx_len[ 0 ] = len;
  memcpy( ent->pfx_data[ 0 ], pfx, (ulong)len );
  ent->pfx_bitmap[ 0 ] = bitmap;
}

static void
test_prog_ent( fd_arbfilter_prog_ent_t * ent,
               uchar const *             key,
               uchar                     len,
               uchar const *             pfx ) {
  test_prog_ent_bm( ent, key, len, pfx, 0UL );
}

/* test_trace 拼一条指令轨迹：program_id 是交易账户表下标，data 是这条指令
   数据的前 len 个字节。账户映射默认空（acct_cnt 为 0）。 */

static void
test_trace( fd_txn_instr_trace_t * trace,
            ulong                  program_id,
            uchar                  len,
            uchar const *          data ) {
  memset( trace, 0, sizeof(*trace) );
  trace->program_id = (uchar)program_id;
  trace->data_len   = len;
  if( FD_LIKELY( len ) ) memcpy( trace->data, data, (ulong)len );
}

/* test_trace_accts 给一条轨迹补上账户映射：指令的第 i 个账户对应交易账户表
   的 accts[i]。arbfilter 的位图按指令内序号寻址，映射由这里提供。 */

static void
test_trace_accts( fd_txn_instr_trace_t * trace,
                  ulong                  cnt,
                  uchar const *          accts ) {
  FD_TEST( cnt<=FD_TXN_INSTR_TRACE_ACCT_MAX );
  trace->acct_cnt = (uchar)cnt;
  for( ulong i=0UL; i<cnt; i++ ) trace->acct[ i ] = accts[ i ];
}

static void
test_new_join( void * mem ) {
  FD_TEST( fd_arbfilter_footprint()>=sizeof(fd_arbfilter_shmem_t) );
  FD_TEST( fd_arbfilter_align()>=alignof(fd_arbfilter_shmem_t) );

  FD_TEST( fd_arbfilter_new( mem ) );
  fd_arbfilter_shmem_t const * f = fd_arbfilter_join( mem );
  FD_TEST( f );
  FD_TEST( f==(fd_arbfilter_shmem_t const *)mem );
  FD_TEST( f->magic==FD_ARBFILTER_MAGIC );
  FD_TEST( f->version==0UL );
  FD_TEST( f->prog_mask==FD_ARBFILTER_PROG_SLOT_MAX-1UL );
  FD_TEST( f->prog_cnt==0UL );
  FD_TEST( f->pfx_cnt==0UL );
  FD_TEST( f->acct_mask==FD_ARBFILTER_ACCT_SLOT_MAX-1UL );
  FD_TEST( f->acct_cnt==0UL );
  FD_TEST( f->stat_prog==0UL && f->stat_pfxmiss==0UL && f->stat_acct==0UL );
  FD_TEST( f->stat_skip==0UL && f->stat_published==0UL && f->stat_noacct==0UL );
  FD_TEST( f->stat_traceovf==0UL && f->stat_bm_oor==0UL );
  FD_TEST( f->stat_trunc==0UL && f->stat_ns==0UL );

  /* 未格式化的内存与错位的指针都必须被 join 拒绝。 */
  FD_TEST( !fd_arbfilter_join( NULL ) );
  uchar junk[ 4096 ] __attribute__((aligned(FD_ARBFILTER_ALIGN)));
  memset( junk, 0, sizeof(junk) );
  FD_TEST( !fd_arbfilter_join( junk ) );
  FD_TEST( !fd_arbfilter_join( (uchar *)mem+1UL ) );
  FD_TEST( !fd_arbfilter_new( NULL ) );
  FD_TEST( !fd_arbfilter_new( (uchar *)mem+1UL ) );

  /* 表项与对象的字节布局是跨进程 ABI（fd crate 逐位镜像同一份布局）。 */
  FD_TEST( sizeof(fd_txn_instr_trace_t)==76UL );
  FD_TEST( sizeof(fd_arbfilter_pfx_t )==24UL );
  FD_TEST( sizeof(fd_arbfilter_ent_t )==33UL );
  FD_TEST( sizeof(fd_arbfilter_prog_t)==36UL );
  FD_TEST( sizeof(fd_arbfilter_rule_t)==41UL );
  FD_TEST( sizeof(fd_arbfilter_prog_ent_t)==1128UL );
  FD_TEST( sizeof(fd_arbfilter_shmem_t)==170632UL );
}

static void
test_prog_set( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog_a[ 32UL ];
  uchar prog_b[ 32UL ];
  test_key( prog_a, 1UL, 7U );
  test_key( prog_b, 2UL, 7U );

  /* 程序 A 挂两条规则（1 字节与 8 字节各一条，说明不定长），程序 B 挂一条。 */
  uchar pfx1[ 1UL ] = { 0x07U };
  uchar pfx8[ 8UL ] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U };

  fd_arbfilter_prog_ent_t ents[ 2UL ];
  test_prog_ent( &ents[ 0 ], prog_a, 1U, pfx1 );
  ents[ 0 ].pfx_cnt      = 2U;
  ents[ 0 ].pfx_len[ 1 ] = 8U;
  memcpy( ents[ 0 ].pfx_data[ 1 ], pfx8, 8UL );
  ents[ 0 ].pfx_bitmap[ 1 ] = (1UL<<0)|(1UL<<2);
  test_prog_ent_bm( &ents[ 1 ], prog_b, 1U, pfx1, 1UL<<3 );

  ulong ver = f->version;
  FD_TEST( fd_arbfilter_prog_set( f, 2UL, ents )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==2UL );
  FD_TEST( f->pfx_cnt==3UL );   /* A 两条规则 + B 一条规则 */

  /* 两个程序都能查到槽位，前缀区按安装顺序连续排布。 */
  ulong slot_a = fd_arbfilter_prog_idx( f, prog_a );
  ulong slot_b = fd_arbfilter_prog_idx( f, prog_b );
  FD_TEST( slot_a!=ULONG_MAX );
  FD_TEST( slot_b!=ULONG_MAX );
  FD_TEST( f->prog[ slot_a ].pfx_cnt==2U );
  FD_TEST( f->prog[ slot_b ].pfx_cnt==1U );

  ulong off = (ulong)f->prog[ slot_a ].pfx_off;
  FD_TEST( off+2UL<=FD_ARBFILTER_PFX_MAX );
  FD_TEST( f->pfx[ off     ].len==1U );
  FD_TEST( f->pfx[ off     ].pfx[ 0 ]==0x07U );
  FD_TEST( f->pfx[ off + 1UL ].len==8U );
  FD_TEST( !memcmp( f->pfx[ off + 1UL ].pfx, pfx8, 8UL ) );
  /* 位图跟着前缀落位：同一条规则的账户集合不能被别的规则覆盖。 */
  FD_TEST( f->pfx[ off     ].bitmap==0UL );
  FD_TEST( f->pfx[ off + 1UL ].bitmap==((1UL<<0)|(1UL<<2)) );
  ulong off_b = (ulong)f->prog[ slot_b ].pfx_off;
  FD_TEST( f->prog[ slot_b ].pfx_cnt==1U );
  FD_TEST( f->pfx[ off_b ].bitmap==(1UL<<3) );
  /* 前缀区尾部的字节必须是 0：记录里逐字节比较，尾部残留会误判。 */
  FD_TEST( f->pfx[ off + 1UL ].pfx[ 0 ]==0x11U );

  /* 重复的程序 id 只存一份，首个出现的那组前缀生效。 */
  fd_arbfilter_prog_ent_t dup[ 2UL ];
  test_prog_ent( &dup[ 0 ], prog_a, 1U, pfx1 );
  test_prog_ent( &dup[ 1 ], prog_a, 1U, pfx8 ); /* 8 字节长于 pfx1，作为「第二个」被忽略 */
  dup[ 1 ].pfx_len[ 0 ] = 1U;
  dup[ 1 ].pfx_data[ 0 ][ 0 ] = 0x09U;
  FD_TEST( fd_arbfilter_prog_set( f, 2UL, dup )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt==1UL );
  slot_a = fd_arbfilter_prog_idx( f, prog_a );
  FD_TEST( slot_a!=ULONG_MAX );
  FD_TEST( f->pfx[ (ulong)f->prog[ slot_a ].pfx_off ].pfx[ 0 ]==0x07U );

  /* 越界与非法输入一律失败，且不动运行中的表。 */
  fd_arbfilter_prog_ent_t bad[ 1UL ];
  test_prog_ent( &bad[ 0 ], prog_b, 1U, pfx1 );
  /* 一条规则都没有的程序表项：结构上要求每条规则都说清指令与账户，拒绝安装。 */
  bad[ 0 ].pfx_cnt = 0U;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, bad )==-1 );
  bad[ 0 ].pfx_cnt = (uchar)( FD_ARBFILTER_PFX_PER_PROG_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, bad )==-1 );
  bad[ 0 ].pfx_cnt = 1U;
  bad[ 0 ].pfx_len[ 0 ] = 0U;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, bad )==-1 );
  bad[ 0 ].pfx_len[ 0 ] = (uchar)( FD_ARBFILTER_PFX_SZ_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, bad )==-1 );
  FD_TEST( fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX+1UL, ents )==-1 );
  FD_TEST( f->version==ver );      /* 失败的请求不推进序号 */
  FD_TEST( f->prog_cnt==1UL );     /* 表保持原样 */

  /* 空请求清空程序表与前缀区。 */
  FD_TEST( fd_arbfilter_prog_set( f, 0UL, NULL )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==0UL );
  FD_TEST( f->pfx_cnt==0UL );
  FD_TEST( fd_arbfilter_prog_idx( f, prog_a )==ULONG_MAX );

  /* 装到条目上限：装载率 0.5，所有成员仍然命中，表外的 key 判为未命中。 */
  fd_arbfilter_prog_ent_t full[ FD_ARBFILTER_PROG_ENTRY_MAX ];
  uchar full_key[ FD_ARBFILTER_PROG_ENTRY_MAX ][ 32UL ];
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    test_key( full_key[ i ], 100UL+i, 11U );
    test_prog_ent( &full[ i ], full_key[ i ], 1U, pfx1 );
  }
  FD_TEST( fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX, full )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==FD_ARBFILTER_PROG_ENTRY_MAX );
  FD_TEST( f->pfx_cnt==FD_ARBFILTER_PROG_ENTRY_MAX );
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ )
    FD_TEST( fd_arbfilter_prog_idx( f, full_key[ i ] )!=ULONG_MAX );
  uchar absent[ 32UL ];
  test_key( absent, FD_ARBFILTER_PROG_ENTRY_MAX+17UL, 11U );
  FD_TEST( fd_arbfilter_prog_idx( f, absent )==ULONG_MAX );
  (void)ver;
}

/* test_prog_set_pfx_pool 钉住「单程序多条规则」这一维的容量：一个程序挂满
   FD_ARBFILTER_PFX_PER_PROG_MAX 条，判定必须能扫到最末一条；再把规则区铺满
   （条目上限 × 单程序上限 = 前缀区容量），前缀坐标仍在 ushort 内、安装顺序与
   计数一致。Rust 侧 PFX_PER_PROG_MAX / PFX_MAX 与对象尺寸镜像同一组数字。 */

static void
test_prog_set_pfx_pool( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  /* 一个程序挂满上限：前缀取 0x00..0x1f 逐条递增，便于核对落位与顺序。 */
  uchar prog[ 32UL ];
  test_key( prog, 301UL, 5U );
  fd_arbfilter_prog_ent_t one[ 1UL ];
  memset( one, 0, sizeof(one) );
  memcpy( one[ 0 ].key, prog, 32UL );
  one[ 0 ].pfx_cnt = (uchar)FD_ARBFILTER_PFX_PER_PROG_MAX;
  for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
    one[ 0 ].pfx_len   [ j ]    = 1U;
    one[ 0 ].pfx_data  [ j ][0] = (uchar)j;
    one[ 0 ].pfx_bitmap[ j ]    = 1UL<<0;
  }
  ulong ver = f->version;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, one )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt==FD_ARBFILTER_PFX_PER_PROG_MAX );

  ulong slot = fd_arbfilter_prog_idx( f, prog );
  FD_TEST( slot!=ULONG_MAX );
  FD_TEST( (ulong)f->prog[ slot ].pfx_cnt==FD_ARBFILTER_PFX_PER_PROG_MAX );
  ulong off = (ulong)f->prog[ slot ].pfx_off;
  FD_TEST( off+FD_ARBFILTER_PFX_PER_PROG_MAX<=FD_ARBFILTER_PFX_MAX );
  for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
    FD_TEST( f->pfx[ off+j ].len==1U );
    FD_TEST( f->pfx[ off+j ].pfx[ 0 ]==(uchar)j );
    FD_TEST( f->pfx[ off+j ].bitmap==1UL<<0 );
  }

  /* 扫描走到最末一条：0x1f 只出现在末尾，前面 31 条都得退掉。 */
  fd_arbfilter_pfx_t const * hit = NULL;
  uchar dlast[ 1UL ] = { (uchar)( FD_ARBFILTER_PFX_PER_PROG_MAX-1UL ) };
  FD_TEST( arbfilter_pfx_match( f, &f->prog[ slot ], dlast, 1UL, &hit ) );
  FD_TEST( hit==&f->pfx[ off+FD_ARBFILTER_PFX_PER_PROG_MAX-1UL ] );

  /* 铺满规则区：条目上限 × 单程序上限恰好等于前缀区容量，一条不剩。 */
  fd_arbfilter_prog_ent_t full[ FD_ARBFILTER_PROG_ENTRY_MAX ];
  memset( full, 0, sizeof(full) );
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    test_key( full[ i ].key, 400UL+i, 5U );
    full[ i ].pfx_cnt = (uchar)FD_ARBFILTER_PFX_PER_PROG_MAX;
    for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
      full[ i ].pfx_len   [ j ]    = 1U;
      full[ i ].pfx_data  [ j ][0] = (uchar)j;
      full[ i ].pfx_bitmap[ j ]    = 0UL;
    }
  }
  FD_TEST( fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX, full )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==FD_ARBFILTER_PROG_ENTRY_MAX );
  FD_TEST( f->pfx_cnt==FD_ARBFILTER_PFX_MAX );

  /* 最后装入的那个程序占住规则区末尾：坐标没有回绕，也没有越出容量。 */
  ulong last = fd_arbfilter_prog_idx( f, full[ FD_ARBFILTER_PROG_ENTRY_MAX-1UL ].key );
  FD_TEST( last!=ULONG_MAX );
  ulong last_off = (ulong)f->prog[ last ].pfx_off;
  FD_TEST( last_off+FD_ARBFILTER_PFX_PER_PROG_MAX==FD_ARBFILTER_PFX_MAX );
  FD_TEST( f->pfx[ FD_ARBFILTER_PFX_MAX-1UL ].pfx[ 0 ]==(uchar)( FD_ARBFILTER_PFX_PER_PROG_MAX-1UL ) );
  (void)ver;
}

static void
test_acct_set( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar keys[ FD_ARBFILTER_ACCT_ENTRY_MAX ][ 32UL ];
  for( ulong i=0UL; i<FD_ARBFILTER_ACCT_ENTRY_MAX; i++ ) test_key( keys[ i ], i, 11U );

  ulong ver = f->version;

  /* 少量热账户：全部命中，未列出的 key 不命中。 */
  ulong cnt = 64UL;
  FD_TEST( fd_arbfilter_acct_set( f, cnt, (uchar const (*)[32UL])keys )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->acct_cnt==cnt );
  for( ulong i=0UL; i<cnt; i++ ) FD_TEST( fd_arbfilter_acct_idx( f, keys[ i ] )!=ULONG_MAX );
  for( ulong i=cnt; i<cnt+64UL; i++ ) FD_TEST( fd_arbfilter_acct_idx( f, keys[ i ] )==ULONG_MAX );

  /* 重复 key 只存一份。 */
  uchar dup[ 4UL ][ 32UL ];
  memcpy( dup[ 0 ], keys[ 0 ], 32UL );
  memcpy( dup[ 1 ], keys[ 7 ], 32UL );
  memcpy( dup[ 2 ], keys[ 0 ], 32UL );
  memcpy( dup[ 3 ], keys[ 7 ], 32UL );
  FD_TEST( fd_arbfilter_acct_set( f, 4UL, (uchar const (*)[32UL])dup )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->acct_cnt==2UL );
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 0 ] )!=ULONG_MAX );
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 7 ] )!=ULONG_MAX );
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 1 ] )==ULONG_MAX );

  /* 边界：装到条目上限。装载率因此只有 0.5，所有成员仍然命中，表外的
     key 在走完它所在的那条探测链之后判为未命中。 */
  FD_TEST( fd_arbfilter_acct_set( f, FD_ARBFILTER_ACCT_ENTRY_MAX, (uchar const (*)[32UL])keys )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->acct_cnt==FD_ARBFILTER_ACCT_ENTRY_MAX );
  for( ulong i=0UL; i<FD_ARBFILTER_ACCT_ENTRY_MAX; i++ ) FD_TEST( fd_arbfilter_acct_idx( f, keys[ i ] )!=ULONG_MAX );
  uchar absent[ 32UL ];
  test_key( absent, FD_ARBFILTER_ACCT_ENTRY_MAX+17UL, 11U );
  FD_TEST( fd_arbfilter_acct_idx( f, absent )==ULONG_MAX );

  /* 条目数超限：失败且表保持原样。 */
  FD_TEST( fd_arbfilter_acct_set( f, FD_ARBFILTER_ACCT_ENTRY_MAX+1UL, (uchar const (*)[32UL])keys )==-1 );
  FD_TEST( f->version==ver );
  FD_TEST( f->acct_cnt==FD_ARBFILTER_ACCT_ENTRY_MAX );

  /* 空请求清空热账户表。 */
  FD_TEST( fd_arbfilter_acct_set( f, 0UL, NULL )==0 );
  ver = test_check_version( f, ver );
  FD_TEST( f->acct_cnt==0UL );
  for( ulong i=0UL; i<8UL; i++ ) FD_TEST( fd_arbfilter_acct_idx( f, keys[ i ] )==ULONG_MAX );
  (void)ver;
}

/* test_pfx_match 单测前缀匹配本身：不定长（1 字节与 8 字节）、指令数据比
   前缀短、以及「表项一条规则都没有时一律不匹配」的防御分支。 */

static void
test_pfx_match( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog_a[ 32UL ];
  uchar prog_b[ 32UL ];
  test_key( prog_a, 21UL, 3U );
  test_key( prog_b, 22UL, 3U );

  uchar pfx1[ 1UL ] = { 0x07U };
  uchar pfx8[ 8UL ] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U };
  fd_arbfilter_prog_ent_t ents[ 2UL ];
  test_prog_ent( &ents[ 0 ], prog_a, 1U, pfx1 );
  ents[ 0 ].pfx_cnt      = 2U;
  ents[ 0 ].pfx_len[ 1 ] = 8U;
  memcpy( ents[ 0 ].pfx_data[ 1 ], pfx8, 8UL );
  test_prog_ent_bm( &ents[ 1 ], prog_b, 1U, pfx1, 1UL<<1 );
  FD_TEST( fd_arbfilter_prog_set( f, 2UL, ents )==0 );

  ulong slot_a = fd_arbfilter_prog_idx( f, prog_a );
  ulong slot_b = fd_arbfilter_prog_idx( f, prog_b );
  FD_TEST( slot_a!=ULONG_MAX && slot_b!=ULONG_MAX );

  fd_arbfilter_pfx_t const * hit = NULL;

  /* 1 字节前缀：指令数据恰好以它开头就命中。 */
  uchar d7[ 1UL ] = { 0x07U };
  FD_TEST( arbfilter_pfx_match( f, &f->prog[ slot_a ], d7, 1UL, &hit ) );
  FD_TEST( hit && hit->len==1U && hit->pfx[ 0 ]==0x07U );

  /* 同一个程序的另一条前缀：8 字节，逐字节比完才命中。 */
  uchar d8[ 8UL ] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U };
  hit = NULL;
  FD_TEST( arbfilter_pfx_match( f, &f->prog[ slot_a ], d8, 8UL, &hit ) );
  FD_TEST( hit && hit->len==8U && !memcmp( hit->pfx, d8, 8UL ) );

  /* 前缀比指令数据长：不匹配（前缀是「必须以这几个字节开头」，不做模糊匹配）。 */
  hit = NULL;
  FD_TEST( !arbfilter_pfx_match( f, &f->prog[ slot_a ], d8, 4UL, &hit ) );
  FD_TEST( !arbfilter_pfx_match( f, &f->prog[ slot_a ], d8, 0UL, &hit ) );

  /* 前缀与数据长度相同但内容不同：不匹配。 */
  uchar d9[ 8UL ] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x99U };
  FD_TEST( !arbfilter_pfx_match( f, &f->prog[ slot_a ], d9, 8UL, &hit ) );

  /* 前缀区里带的位图要能被原样读回（同一程序的多条规则各带自己的位图）。 */
  hit = NULL;
  FD_TEST( arbfilter_pfx_match( f, &f->prog[ slot_b ], d7, 1UL, &hit ) );
  FD_TEST( hit && hit->bitmap==(1UL<<1) );

  /* pfx_cnt==0 的表项：prog_set 会拒绝安装，这里直接把字段清掉，钉住判定侧
     的防御分支——一律不匹配，而不是「任意指令命中」。 */
  f->prog[ slot_b ].pfx_cnt = 0U;
  hit = (fd_arbfilter_pfx_t const *)1;
  FD_TEST( !arbfilter_pfx_match( f, &f->prog[ slot_b ], d9, 8UL, &hit ) );
  FD_TEST( !hit );
}

/* test_match 覆盖判定规则本身。一笔典型交易用 5 个账户：付款方、两个被关注
   的程序、一个池账户、一个热账户。 */

static void
test_match( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar payer [ 32UL ];
  uchar prog_a[ 32UL ];
  uchar prog_b[ 32UL ];
  uchar pool  [ 32UL ];
  uchar hot   [ 32UL ];
  test_key( payer,  31UL, 5U );
  test_key( prog_a, 32UL, 5U );
  test_key( prog_b, 33UL, 5U );
  test_key( pool,   34UL, 5U );
  test_key( hot,    35UL, 5U );

  uchar pfx1[ 1UL ] = { 0x07U };
  fd_arbfilter_prog_ent_t ents[ 2UL ];
  test_prog_ent( &ents[ 0 ], prog_a, 1U, pfx1 );
  uchar pfx9[ 1UL ] = { 0x09U };
  test_prog_ent( &ents[ 1 ], prog_b, 1U, pfx9 );
  FD_TEST( fd_arbfilter_prog_set( f, 2UL, ents )==0 );

  /* 本用例只验证规则匹配，因此不装热账户表：装了之后「程序命中但前缀不中」
     会按设计落回账户表，位掩码里会多一位 HOT_ACCOUNT。账户表兜底的用例在
     test_match_acc_fallback。 */

  uchar accs[ 5UL ][ 32UL ];
  memcpy( accs[ 0 ], payer,  32UL );
  memcpy( accs[ 1 ], prog_a, 32UL );
  memcpy( accs[ 2 ], prog_b, 32UL );
  memcpy( accs[ 3 ], pool,   32UL );
  memcpy( accs[ 4 ], hot,    32UL );

  fd_txn_instr_trace_t trace[ 4UL ];
  fd_arbfilter_rule_t  rules[ 4UL ];
  ulong                rule_cnt = 0UL;
  uchar                keys[ 8UL ][ 32UL ];
  ulong                key_cnt  = 0UL;

  uchar d7[ 1UL ] = { 0x07U };
  uchar d8[ 1UL ] = { 0x08U };

  /* 1）程序在表里且前缀匹配 → PROG_PREFIX，规则带上命中的那条前缀。 */
  test_trace( &trace[ 0 ], 1UL, 1U, d7 );
  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                                    NULL, NULL, NULL, 1,
                                    trace, 1UL, 0,
                                    rules, &rule_cnt, 4UL,
                                    keys, &key_cnt, 8UL,
                                    NULL, NULL, 0UL,
                                    NULL, NULL, 0UL,
                                    NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==1UL );
  FD_TEST( !memcmp( rules[ 0 ].program, prog_a, 32UL ) );
  FD_TEST( rules[ 0 ].pfx_len==1U && rules[ 0 ].pfx[ 0 ]==0x07U );

  /* 2）程序命中但前缀不匹配 → 只有诊断位，没有规则（这笔交易会落到热账户表）。 */
  test_trace( &trace[ 0 ], 1UL, 1U, d8 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                              NULL, NULL, NULL, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 8UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_PFX_MISS );
  FD_TEST( rule_cnt==0UL );

  /* 3）程序命中、指令数据比前缀短 → 同样只是 PFX_MISS。 */
  uchar d11[ 1UL ] = { 0x11U }; /* 8 字节前缀的首字节，数据只有 1 字节 */
  test_trace( &trace[ 0 ], 1UL, 1U, d11 );
  FD_TEST( fd_arbfilter_match( f, (uchar const *)accs, 5UL, trace, 1UL )==FD_ARBFILTER_BIT_PFX_MISS );

  /* 4）另一个程序命中它自己的那条规则：规则里的前缀是 B 的 0x09，不是 A 的。 */
  uchar d9[ 1UL ] = { 0x09U };
  test_trace( &trace[ 0 ], 2UL, 1U, d9 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                              NULL, NULL, NULL, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 8UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==1UL );
  FD_TEST( !memcmp( rules[ 0 ].program, prog_b, 32UL ) );
  FD_TEST( rules[ 0 ].pfx_len==1U && rules[ 0 ].pfx[ 0 ]==0x09U );

  /* 5）多条指令、多组规则：两个程序各命中一条规则，两条都要记下来。 */
  test_trace( &trace[ 0 ], 1UL, 1U, d7 );
  test_trace( &trace[ 1 ], 2UL, 1U, d9 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                              NULL, NULL, NULL, 1,
                              trace, 2UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 8UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==2UL );

  /* 6）同一条指令在轨迹里重复出现：只记一条规则。 */
  test_trace( &trace[ 0 ], 1UL, 1U, d7 );
  test_trace( &trace[ 1 ], 1UL, 1U, d7 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                              NULL, NULL, NULL, 1,
                              trace, 2UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 8UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( rule_cnt==1UL );

  /* 7）空轨迹、也没有热账户：不命中。 */
  FD_TEST( fd_arbfilter_match( f, (uchar const *)accs, 5UL, NULL, 0UL )==0UL );
  test_trace( &trace[ 0 ], 0UL, 0U, NULL ); /* 付款方不是关注程序 */
  FD_TEST( fd_arbfilter_match( f, (uchar const *)accs, 5UL, trace, 1UL )==0UL );

  /* 8）轨迹溢出标志不改变判定（只有统计用到它）：仍按已记录的指令判。 */
  test_trace( &trace[ 0 ], 1UL, 1U, d7 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 5UL,
                              NULL, NULL, NULL, 1,
                              trace, 1UL, 1 /* overflow */,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 8UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );

  /* 9）轨迹里的 program_id 越界（交易数据不一致）：跳过该条，不崩。 */
  test_trace( &trace[ 0 ], 200UL, 1U, d7 );
  FD_TEST( fd_arbfilter_match( f, (uchar const *)accs, 5UL, trace, 1UL )==0UL );
  (void)pool;
}

/* test_match_acc_fallback 覆盖第二段判定：程序表没命中（或程序命中而前缀全
   不中）时，热账户表对「会被提交」的账户兜底。 */

static void
test_match_acc_fallback( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog_a[ 32UL ];
  uchar pool  [ 32UL ];
  uchar payer [ 32UL ];
  test_key( prog_a, 41UL, 6U );
  test_key( pool,   42UL, 6U );
  test_key( payer,  43UL, 6U );

  uchar pfx1[ 1UL ] = { 0x07U };
  fd_arbfilter_prog_ent_t ents[ 1UL ];
  test_prog_ent( &ents[ 0 ], prog_a, 1U, pfx1 );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ents )==0 );

  uchar acct_tbl[ 1UL ][ 32UL ];
  memcpy( acct_tbl[ 0 ], pool, 32UL );
  FD_TEST( fd_arbfilter_acct_set( f, 1UL, (uchar const (*)[32UL])acct_tbl )==0 );

  /* 交易账户表：payer、prog_a、pool。指令的 program_id 指向 prog_a（下标 1），
     这样「程序命中但前缀不中」才有意义；pool 是热账户。 */
  uchar accs[ 3UL ][ 32UL ];
  memcpy( accs[ 0 ], payer,  32UL );
  memcpy( accs[ 1 ], prog_a, 32UL );
  memcpy( accs[ 2 ], pool,   32UL );

  uchar writable[ 3UL ] = { 1U, 1U, 1U };
  uchar touched [ 3UL ] = { 1U, 1U, 1U };
  uchar acquired[ 3UL ] = { 1U, 1U, 1U };

  fd_txn_instr_trace_t trace[ 1UL ];
  fd_arbfilter_rule_t  rules[ 2UL ];
  ulong                rule_cnt = 0UL;
  uchar                keys[ 4UL ][ 32UL ];
  ulong                key_cnt  = 0UL;

  /* 1）程序命中但前缀不中，池账户可提交 → 落回热账户表并命中。 */
  uchar d8[ 1UL ] = { 0x08U };
  test_trace( &trace[ 0 ], 1UL, 1U, d8 );
  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, 3UL,
                                    writable, touched, acquired, 1,
                                    trace, 1UL, 0,
                                    rules, &rule_cnt, 2UL,
                                    keys, &key_cnt, 4UL,
                                    NULL, NULL, 0UL,
                                    NULL, NULL, 0UL,
                                    NULL );
  FD_TEST( bits==( FD_ARBFILTER_BIT_PFX_MISS|FD_ARBFILTER_BIT_HOT_ACCOUNT ) );
  FD_TEST( rule_cnt==0UL );

  /* 2）完全没碰关注程序（例如只有 system 程序给池子账户转 SOL）：程序表
       未命中，账户表照样兜底。这是旧「程序过滤先行」短路留下的缺口。 */
  uchar d0[ 1UL ] = { 0x00U };
  test_trace( &trace[ 0 ], 0UL, 1U, d0 );
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 3UL,
                              writable, touched, acquired, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 2UL,
                              keys, &key_cnt, 4UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==FD_ARBFILTER_BIT_HOT_ACCOUNT );
  FD_TEST( key_cnt==3UL ); /* 三个账户都可提交，全部带出 */

  /* 3）池账户在表里但不会被提交（没有被改动）：不命中。 */
  touched[ 2 ] = 0U;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 3UL,
                              writable, touched, acquired, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 2UL,
                              keys, &key_cnt, 4UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==0UL );
  FD_TEST( key_cnt==0UL );

  /* 4）交易失败（commit_ok=0）：没有任何账户会被提交，也不命中。 */
  touched[ 2 ] = 1U;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, 3UL,
                              writable, touched, acquired, 0,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 2UL,
                              keys, &key_cnt, 4UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              NULL );
  FD_TEST( bits==0UL );
}

/* test_collect_prog_bitmap 覆盖 program + 前缀命中后的账户收集：账户列表只看
   规则位图，不做提交判据过滤。

   一笔交易 6 个账户，被调用的关注程序在 accs[5]。指令有 4 个账户，按指令顺序
   映射到交易账户表下标 {4, 3, 0, 5}：

     规则 1（前缀 07）位图 bit1|bit3 → accs[3]、accs[5]
     规则 2（前缀 08）位图 bit0|bit3 → accs[4]、accs[5]（与规则 1 重复）

   期望：三条不同的 key，顺序按规则、再按位号；只读、未改动、没有 accdb 引用
   的账户照样带出。 */

static void
test_collect_prog_bitmap( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog_a[ 32UL ];
  test_key( prog_a, 51UL, 8U );

  uchar pfx7[ 1UL ] = { 0x07U };
  uchar pfx8[ 1UL ] = { 0x08U };
  fd_arbfilter_prog_ent_t ents[ 1UL ];
  test_prog_ent_bm( &ents[ 0 ], prog_a, 1U, pfx7, (1UL<<1)|(1UL<<3) );
  ents[ 0 ].pfx_cnt            = 2U;
  ents[ 0 ].pfx_len   [ 1 ]    = 1U;
  ents[ 0 ].pfx_data  [ 1 ][0] = 0x08U;
  ents[ 0 ].pfx_bitmap[ 1 ]    = (1UL<<0)|(1UL<<3);
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ents )==0 );

  enum { ACC_CNT = 6UL };
  uchar accs[ ACC_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACC_CNT; i++ ) test_key( accs[ i ], 60UL+i, 9U );
  memcpy( accs[ 5 ], prog_a, 32UL );

  /* 全部不可提交：只读、未改动、没有 accdb 引用。位图选中的账户仍要带出。 */
  uchar writable[ ACC_CNT ] = { 0U, 0U, 0U, 0U, 0U, 0U };
  uchar touched [ ACC_CNT ] = { 0U, 0U, 0U, 0U, 0U, 0U };
  uchar acquired[ ACC_CNT ] = { 0U, 0U, 0U, 0U, 0U, 0U };

  fd_txn_instr_trace_t trace[ 2UL ];
  uchar map[ 4UL ] = { 4U, 3U, 0U, 5U };
  test_trace      ( &trace[ 0 ], 5UL, 1U, pfx7 );
  test_trace_accts( &trace[ 0 ], 4UL, map );

  fd_arbfilter_rule_t rules[ 4UL ];
  fd_arbfilter_hit_t  hits [ 4UL ];
  uchar               indices[ 8UL ];
  ulong               rule_cnt   = 0UL;
  uchar               keys[ ACC_CNT ][ 32UL ];
  ulong               key_cnt    = 0UL;
  ulong               idx_cnt    = 0UL;
  ulong               hit_cnt    = 0UL;
  int                 keys_trunc = 0;

  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                                    writable, touched, acquired, 1,
                                    trace, 1UL, 0,
                                    rules, &rule_cnt, 4UL,
                                    keys, &key_cnt, ACC_CNT,
                                    indices, &idx_cnt, ACC_CNT,
                                    hits, &hit_cnt, ACC_CNT,
                                    &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==1UL );
  FD_TEST( key_cnt==2UL );
  FD_TEST( keys_trunc==0 );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 3 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 1 ], accs[ 5 ], 32UL ) );
  /* 一条实例、两条引用：引用指回账户表，账户表里这两条各占一格。 */
  FD_TEST( hit_cnt==1UL );
  FD_TEST( hits[ 0 ].rule_idx==0U );
  FD_TEST( hits[ 0 ].idx_off==0U && hits[ 0 ].idx_len==2U );
  FD_TEST( indices[ 0 ]==0U && indices[ 1 ]==1U );

  /* 两条规则同时命中（同一笔交易里两条指令）：账户按并集去重，重复的 accs[5]
     只出现一次，顺序是「规则 1 的位 1、位 3，再规则 2 的位 0」；归属按首次
     选中它的规则记。 */
  test_trace      ( &trace[ 1 ], 5UL, 1U, pfx8 );
  test_trace_accts( &trace[ 1 ], 4UL, map );
  rule_cnt = 0UL;
  key_cnt  = 0UL;
  idx_cnt  = 0UL;
  hit_cnt  = 0UL;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              writable, touched, acquired, 1,
                              trace, 2UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, ACC_CNT,
                              indices, &idx_cnt, ACC_CNT,
                              hits, &hit_cnt, ACC_CNT,
                              &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==2UL );
  FD_TEST( key_cnt==3UL );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 3 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 1 ], accs[ 5 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 2 ], accs[ 4 ], 32UL ) );
  /* 两条实例：规则 0 选 accs[3]、accs[5]；规则 1 选 accs[4]、accs[5]。accs[5] 被
     两条实例共用，在账户表里只占一格（下标 1），两条实例都指回它。 */
  FD_TEST( hit_cnt==2UL );
  FD_TEST( hits[ 0 ].rule_idx==0U && hits[ 0 ].idx_off==0U && hits[ 0 ].idx_len==2U );
  FD_TEST( hits[ 1 ].rule_idx==1U && hits[ 1 ].idx_off==2U && hits[ 1 ].idx_len==2U );
  FD_TEST( indices[ 0 ]==0U && indices[ 1 ]==1U );
  FD_TEST( indices[ 2 ]==2U && indices[ 3 ]==1U );

  /* 位图里的位超出该指令的账户数：该位被忽略，同时置诊断位（配置错要现形）。 */
  ents[ 0 ].pfx_cnt      = 1U;
  ents[ 0 ].pfx_bitmap[0] = (1UL<<0)|(1UL<<9);
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ents )==0 );
  rule_cnt = 0UL;
  key_cnt  = 0UL;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              writable, touched, acquired, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, ACC_CNT,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==( FD_ARBFILTER_BIT_PROG_PREFIX|FD_ARBFILTER_BIT_BM_OOR ) );
  FD_TEST( key_cnt==1UL );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 4 ], 32UL ) );

  /* 位图全 0：规则命中，但没有账户可发布（只用于统计的用法）。 */
  ents[ 0 ].pfx_bitmap[ 0 ] = 0UL;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ents )==0 );
  rule_cnt = 0UL;
  key_cnt  = 0UL;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              writable, touched, acquired, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, ACC_CNT,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( key_cnt==0UL );

  /* 只判定不收集（keys 为 NULL）与带收集的命中结论必须一致。 */
  FD_TEST( fd_arbfilter_match( f, (uchar const *)accs, ACC_CNT, trace, 1UL )==FD_ARBFILTER_BIT_PROG_PREFIX );
}

/* test_collect_same_rule_twice 钉住本次改动的核心场景：同一个 program+prefix 被
   一笔交易里的两条指令调用、账户不同。

   平铺记录时代这只能表达成「一条规则 + 账户并集」，消费侧靠「键数多于位号数」猜
   有没有第二份实例，猜错就刷新错池。实例化之后是两条实例共用一条规则：各自的账户
   段记在索引表里，共享账户（程序级配置这类）在账户表里只占一格。

   这条用例同时是 `arbfilter_rule_push` 那个旧 bug 的钉子：它曾经在规则重复时返回
   「现有条数」而不是已有下标，于是第二条实例的 rule_idx 越界、读者只能当成 NONE。 */

static void
test_collect_same_rule_twice( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog[ 32UL ];
  test_key( prog, 91UL, 6U );
  uchar pfx7[ 1UL ] = { 0x07U };

  /* 一条规则：位图选指令的第 0 与第 2 个账户。 */
  fd_arbfilter_prog_ent_t ent[ 1UL ];
  test_prog_ent_bm( &ent[ 0 ], prog, 1U, pfx7, (1UL<<0)|(1UL<<2) );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ent )==0 );

  enum { ACC_CNT = 6UL };
  uchar accs[ ACC_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACC_CNT; i++ ) test_key( accs[ i ], 120UL+i, 6U );
  memcpy( accs[ 5 ], prog, 32UL );

  /* 两条指令同程序同前缀、映射不同：
       第一条 位0→accs[0]，位2→accs[2]
       第二条 位0→accs[3]，位2→accs[2]（accs[2] 是共享账户） */
  fd_txn_instr_trace_t trace[ 2UL ];
  uchar map_a[ 3UL ] = { 0U, 1U, 2U };
  uchar map_b[ 3UL ] = { 3U, 1U, 2U };
  test_trace      ( &trace[ 0 ], 5UL, 1U, pfx7 );
  test_trace_accts( &trace[ 0 ], 3UL, map_a );
  test_trace      ( &trace[ 1 ], 5UL, 1U, pfx7 );
  test_trace_accts( &trace[ 1 ], 3UL, map_b );

  fd_arbfilter_rule_t rules[ FD_ARBNOTIFY_RULE_MAX ];
  fd_arbfilter_hit_t  hits [ FD_ARBNOTIFY_HIT_MAX  ];
  uchar               keys   [ FD_ARBNOTIFY_KEY_MAX ][ 32UL ];
  uchar               indices[ FD_ARBNOTIFY_IDX_MAX  ];
  ulong               rule_cnt = 0UL;
  ulong               key_cnt  = 0UL;
  ulong               hit_cnt  = 0UL;
  ulong               idx_cnt  = 0UL;
  int                 keys_trunc = 0;

  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                                     NULL, NULL, NULL, 1,
                                     trace, 2UL, 0,
                                     rules, &rule_cnt, FD_ARBNOTIFY_RULE_MAX,
                                     keys, &key_cnt, FD_ARBNOTIFY_KEY_MAX,
                                     indices, &idx_cnt, FD_ARBNOTIFY_IDX_MAX,
                                     hits, &hit_cnt, FD_ARBNOTIFY_HIT_MAX,
                                     &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( keys_trunc==0 );

  /* 一条规则、两条实例。 */
  FD_TEST( rule_cnt==1UL );
  FD_TEST( hit_cnt==2UL );
  FD_TEST( hits[ 0 ].rule_idx==0U );   /* 旧 bug：这里会是 1（越界）→ 读者当成 NONE */
  FD_TEST( hits[ 1 ].rule_idx==0U );
  FD_TEST( hits[ 0 ].idx_off==0U && hits[ 0 ].idx_len==2U );
  FD_TEST( hits[ 1 ].idx_off==2U && hits[ 1 ].idx_len==2U );

  /* 账户表：accs[0]、accs[2]、accs[3]；共享的 accs[2] 只占一格。 */
  FD_TEST( key_cnt==3UL );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 0 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 1 ], accs[ 2 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 2 ], accs[ 3 ], 32UL ) );

  /* 两条实例各自指回共享格 1。 */
  FD_TEST( idx_cnt==4UL );
  FD_TEST( indices[ 0 ]==0U && indices[ 1 ]==1U );
  FD_TEST( indices[ 2 ]==2U && indices[ 3 ]==1U );

  /* 记录上同样是两条实例，且归属都落在规则 0 上。 */
  uchar rec_mem[ sizeof(fd_arbnotify_t) ] __attribute__((aligned(alignof(fd_arbnotify_t))));
  fd_arbnotify_t * rec = fd_arbnotify_fill( (fd_arbnotify_t *)rec_mem,
                                            3UL, 3UL, 3UL, 1U, 2U, (ushort)bits,
                                            NULL,
                                            (uchar const *)keys, key_cnt,
                                            indices, idx_cnt,
                                            hits, hit_cnt,
                                            rules, rule_cnt,
                                            keys_trunc );
  FD_TEST( rec->hit_cnt==2U && rec->rule_cnt==1U );
  FD_TEST( rec->hits[ 0 ].rule_idx==0U && rec->hits[ 1 ].rule_idx==0U );
  FD_TEST( rec->hits[ 1 ].idx_off==2U && rec->hits[ 1 ].idx_len==2U );
  FD_TEST( rec->indices[ 3 ]==1U );
}

/* test_collect_rules_full 覆盖「命中的规则比记录装得下的多」（rules_cap 小于
   命中规则数）：规则列表只留前几条，但账户一个都不能丢——它们照样进 keys、
   归属标 NONE，并用 keys_trunc 把「归属不全」告诉读者。 */

static void
test_collect_rules_full( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar prog_a[ 32UL ];
  test_key( prog_a, 71UL, 4U );
  uchar pfx7[ 1UL ] = { 0x07U };
  uchar pfx8[ 1UL ] = { 0x08U };

  /* 一个程序挂两条规则，两条都会命中；各选指令的第 0 个账户。 */
  fd_arbfilter_prog_ent_t ent[ 1UL ];
  test_prog_ent_bm( &ent[ 0 ], prog_a, 1U, pfx7, 1UL<<0 );
  ent[ 0 ].pfx_cnt          = 2U;
  ent[ 0 ].pfx_len[ 1 ]     = 1U;
  ent[ 0 ].pfx_data[ 1 ][0] = 0x08U;
  ent[ 0 ].pfx_bitmap[ 1 ]  = 1UL<<0;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ent )==0 );

  enum { ACC_CNT = 4UL };
  uchar accs[ ACC_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACC_CNT; i++ ) test_key( accs[ i ], 80UL+i, 4U );
  memcpy( accs[ 2 ], prog_a, 32UL );                       /* 程序在 accs[2] */

  fd_txn_instr_trace_t trace[ 2UL ];
  uchar map_a[ 1UL ] = { 0U };                             /* 指令账户 → accs[0] */
  uchar map_b[ 1UL ] = { 1U };                             /* 指令账户 → accs[1] */
  test_trace      ( &trace[ 0 ], 2UL, 1U, pfx7 );
  test_trace_accts( &trace[ 0 ], 1UL, map_a );
  test_trace      ( &trace[ 1 ], 2UL, 1U, pfx8 );
  test_trace_accts( &trace[ 1 ], 1UL, map_b );

  fd_arbfilter_rule_t rules[ 1UL ];
  fd_arbfilter_hit_t  hits [ 4UL ];
  uchar               indices[ 8UL ];
  ulong               rule_cnt   = 0UL;
  uchar               keys[ ACC_CNT ][ 32UL ];
  ulong               key_cnt    = 0UL;
  ulong               idx_cnt    = 0UL;
  ulong               hit_cnt    = 0UL;
  int                 keys_trunc = 0;

  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                                    NULL, NULL, NULL, 1,
                                    trace, 2UL, 0,
                                    rules, &rule_cnt, 1UL,
                                    keys, &key_cnt, ACC_CNT,
                                    indices, &idx_cnt, ACC_CNT,
                                    hits, &hit_cnt, ACC_CNT,
                                    &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( rule_cnt==1UL );      /* 只装得下一条规则 */
  FD_TEST( key_cnt==2UL );       /* 两个账户都在：规则装不下不等于账户可以丢 */
  FD_TEST( keys_trunc==1 );      /* 归属不全，必须让读者看见 */
  FD_TEST( !memcmp( keys[ 0 ], accs[ 0 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 1 ], accs[ 1 ], 32UL ) );
  /* 两条实例都在：规则装不下只影响归属，不影响账户。 */
  FD_TEST( hit_cnt==2UL );
  FD_TEST( hits[ 0 ].rule_idx==0U );
  FD_TEST( hits[ 1 ].rule_idx==FD_ARBFILTER_KEY_RULE_NONE ); /* 规则 1 没记下来 */
  FD_TEST( indices[ 0 ]==0U && indices[ 1 ]==1U );
}

/* test_collect_acc_keys 覆盖热账户表路径的账户收集：命中后带出这笔交易所有会
   被提交的账户，账户列表不按过滤器过滤，只按提交判据过滤（与提交阶段写进账户
   库的那一批逐条对应）。程序表为空，判定直接进第二段。 */

static void
test_collect_acc_keys( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  enum { ACC_CNT = 6UL };
  uchar accs[ ACC_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACC_CNT; i++ ) test_key( accs[ i ], 60UL+i, 9U );

  /* 热账户是 accs[3]。 */
  uchar hot[ 1UL ][ 32UL ];
  memcpy( hot[ 0 ], accs[ 3 ], 32UL );
  FD_TEST( fd_arbfilter_acct_set( f, 1UL, (uchar const (*)[32UL])hot )==0 );

  /* 提交判据的四种反例：只读、可写但没被改动、没有 accdb 引用、以及正常。 */
  uchar writable[ ACC_CNT ] = { 1U, 0U, 1U, 1U, 1U, 0U };
  uchar touched [ ACC_CNT ] = { 1U, 0U  , 1U, 1U, 0U, 1U };
  uchar acquired[ ACC_CNT ] = { 1U, 0U  , 1U, 1U, 1U, 1U };
  /* 会被提交的是 accs[0]、accs[2]、accs[3]（热账户本身）。 */

  fd_arbfilter_rule_t rules[ 4UL ];
  fd_arbfilter_hit_t  hits [ 4UL ];
  uchar               indices[ 8UL ];
  ulong               rule_cnt   = 0UL;
  uchar               keys[ ACC_CNT ][ 32UL ];
  ulong               key_cnt    = 0UL;
  ulong               idx_cnt    = 0UL;
  ulong               hit_cnt    = 0UL;
  int                 keys_trunc = 0;

  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                                    writable, touched, acquired, 1,
                                    NULL, 0UL, 0,
                                    rules, &rule_cnt, 4UL,
                                    keys, &key_cnt, ACC_CNT,
                                    indices, &idx_cnt, ACC_CNT,
                                    hits, &hit_cnt, ACC_CNT,
                                    &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_HOT_ACCOUNT );
  FD_TEST( rule_cnt==0UL );
  FD_TEST( key_cnt==3UL );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 0 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 1 ], accs[ 2 ], 32UL ) );
  FD_TEST( !memcmp( keys[ 2 ], accs[ 3 ], 32UL ) );
  /* 热账户表路径只有一条实例、归属 NONE（而不是 0，0 是合法规则），引用按账户
     表顺序铺满。 */
  FD_TEST( hit_cnt==1UL );
  FD_TEST( hits[ 0 ].rule_idx==FD_ARBFILTER_KEY_RULE_NONE );
  FD_TEST( hits[ 0 ].idx_off==0U && hits[ 0 ].idx_len==3U );
  for( ulong i=0UL; i<3UL; i++ ) FD_TEST( indices[ i ]==(uchar)i );

  /* 容量不足时截断：只带 1 个（发布侧据此置 TRUNCATED 位）。 */
  key_cnt    = 0UL;
  keys_trunc = 0;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              writable, touched, acquired, 1,
                              NULL, 0UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, 1UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_HOT_ACCOUNT );
  FD_TEST( key_cnt==1UL );
  FD_TEST( keys_trunc==1 );
  FD_TEST( !memcmp( keys[ 0 ], accs[ 0 ], 32UL ) );

  /* 交易失败：没有任何账户会被提交，热账户表也不命中。 */
  key_cnt    = 0UL;
  keys_trunc = 0;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              writable, touched, acquired, 0,
                              NULL, 0UL, 0,
                              rules, &rule_cnt, 4UL,
                              keys, &key_cnt, ACC_CNT,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==0UL );
  FD_TEST( key_cnt==0UL );
}

/* test_collect_many_accounts 覆盖「位图选中的账户数超过收集缓冲的容量」。

   账户数上限是 MAX_TX_ACCOUNT_LOCKS（当前 64）；V1 交易的字节上限 4096 且取消了
   地址查找表，账户数会朝这个上限甚至更高处走。这里让一条指令的位图选中全部 64
   个账户，钉住四件事：账户列表停在容量、keys_trunc 置 1、记录上出现 TRUNCATED
   位、刚好装满时不算截断；另外用一个越界的 acc_cnt 确认扫描停在
   FD_ARBFILTER_ACC_MAX，不会顺着坏计数读越界内存。 */

static void
test_collect_many_accounts( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  enum { ACC_CNT = MAX_TX_ACCOUNT_LOCKS };
  static uchar accs[ ACC_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACC_CNT; i++ ) test_key( accs[ i ], 700UL+i, 31U );

  uchar prog[ 32UL ];
  test_key( prog, 800UL, 31U );
  memcpy( accs[ 1 ], prog, 32UL ); /* 被调用的关注程序 */

  uchar pfx7[ 1UL ] = { 0x07U };
  fd_arbfilter_prog_ent_t ent[ 1UL ];
  test_prog_ent_bm( &ent[ 0 ], prog, 1U, pfx7, ~0UL ); /* 位图选中全部 64 个 */
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, ent )==0 );

  /* 指令的 64 个账户按顺序映射到交易账户表：第 i 个 → 下标 i。 */
  static uchar map[ FD_TXN_INSTR_TRACE_ACCT_MAX ];
  for( ulong i=0UL; i<FD_TXN_INSTR_TRACE_ACCT_MAX; i++ ) map[ i ] = (uchar)i;

  fd_txn_instr_trace_t trace[ 1UL ];
  test_trace      ( &trace[ 0 ], 1UL, 1U, pfx7 );
  test_trace_accts( &trace[ 0 ], FD_TXN_INSTR_TRACE_ACCT_MAX, map );

  fd_arbfilter_rule_t rules[ 1UL ];
  ulong               rule_cnt   = 0UL;
  uchar               keys[ FD_ARBNOTIFY_KEY_MAX ][ 32UL ];
  ulong               key_cnt    = 0UL;
  int                 keys_trunc = 0;

  /* 1）收集缓冲比选中的账户窄：只装下 32 个，其余按截断丢弃。 */
  ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                                    NULL, NULL, NULL, 1,
                                    trace, 1UL, 0,
                                    rules, &rule_cnt, 1UL,
                                    keys, &key_cnt, 32UL,
                                    NULL, NULL, 0UL,
                                    NULL, NULL, 0UL,
                                    &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( key_cnt==32UL );
  FD_TEST( keys_trunc==1 );
  FD_TEST( !memcmp( keys[ key_cnt-1UL ], accs[ 31UL ], 32UL ) );

  /* 截断在记录上体现为 TRUNCATED 位。 */
  uchar sig[ 64UL ];
  memset( sig, 0, sizeof(sig) );
  fd_arbnotify_t rec;
  fd_arbnotify_fill( &rec, 1UL, 1UL, 1UL, 1U, 1U, (ushort)bits, sig,
                     (uchar const *)keys, key_cnt,
                     NULL, 0UL,
                     NULL, 0UL,
                     rules, rule_cnt, keys_trunc );
  FD_TEST( rec.flags&FD_ARBNOTIFY_FLAG_TRUNCATED );

  /* 2）缓冲刚好装满记录宽度：不算截断（否则读者会把「刚好装满」误当成丢了账户）。 */
  key_cnt    = 0UL;
  keys_trunc = 0;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_CNT,
                              NULL, NULL, NULL, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 1UL,
                              keys, &key_cnt, FD_ARBNOTIFY_KEY_MAX,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  FD_TEST( key_cnt==ACC_CNT );
  FD_TEST( keys_trunc==0 );

  /* 3）越界的 acc_cnt（两侧布局不同步时会读到这种坏值）：扫描停在
     FD_ARBFILTER_ACC_MAX，结论仍然有界。 */
  key_cnt    = 0UL;
  keys_trunc = 0;
  bits = fd_arbfilter_collect( f, (uchar const *)accs, FD_ARBFILTER_ACC_MAX+64UL,
                              NULL, NULL, NULL, 1,
                              trace, 1UL, 0,
                              rules, &rule_cnt, 1UL,
                              keys, &key_cnt, 32UL,
                              NULL, NULL, 0UL,
                              NULL, NULL, 0UL,
                              &keys_trunc );
  FD_TEST( bits==FD_ARBFILTER_BIT_PROG_PREFIX );
  /* 超过 FD_ARBFILTER_ACC_MAX 的账户下标被当作越界跳过，剩下的仍按位图收。 */
  ulong expect_keys = FD_ARBFILTER_ACC_MAX<32UL ? (ulong)FD_ARBFILTER_ACC_MAX : 32UL;
  FD_TEST( key_cnt==expect_keys );
  FD_TEST( keys_trunc==( FD_ARBFILTER_ACC_MAX<32UL ? 0 : 1 ) );
}

/* test_notify_fill 验证命中记录：三层账户表落位、实例段截断、尾部清零、截断位
   置位。 */

static void
test_notify_fill( void ) {
  /* 布局账目：40 头 + 64 sig + 64*32 账户 + 256 引用 + 16*4 实例 + 8*41 规则。 */
  FD_TEST( sizeof(fd_arbnotify_t)==2800UL );
  FD_TEST( offsetof( fd_arbnotify_t, sig     )==  40UL );
  FD_TEST( offsetof( fd_arbnotify_t, keys    )== 104UL );
  FD_TEST( offsetof( fd_arbnotify_t, indices )==2152UL );
  FD_TEST( offsetof( fd_arbnotify_t, hits    )==2408UL );
  FD_TEST( offsetof( fd_arbnotify_t, rules   )==2472UL );
  FD_TEST( sizeof(fd_arbfilter_hit_t)==4UL );

  uchar keys[ FD_ARBNOTIFY_KEY_MAX+2UL ][ 32UL ];
  for( ulong i=0UL; i<FD_ARBNOTIFY_KEY_MAX+2UL; i++ ) test_key( keys[ i ], 200UL+i, 13U );

  fd_arbfilter_rule_t rules[ FD_ARBNOTIFY_RULE_MAX+2UL ];
  memset( rules, 0, sizeof(rules) );
  for( ulong i=0UL; i<FD_ARBNOTIFY_RULE_MAX+2UL; i++ ) {
    test_key( rules[ i ].program, 300UL+i, 13U );
    rules[ i ].pfx_len = (uchar)( (i&7UL)+1UL );
    for( ulong b=0UL; b<(ulong)rules[ i ].pfx_len; b++ ) rules[ i ].pfx[ b ] = (uchar)( i+b );
  }

  uchar sig[ 64UL ];
  for( ulong i=0UL; i<64UL; i++ ) sig[ i ] = (uchar)( 0xa0U+i );

  uchar rec_mem[ sizeof(fd_arbnotify_t) ] __attribute__((aligned(alignof(fd_arbnotify_t))));

  /* 两条实例：规则 0 引用账户 0、1；规则 1 引用账户 2。账户 1 与账户 2 故意让第二
     条实例的引用段跨过共享格，验证实例只记起止、引用照抄。 */
  fd_arbfilter_hit_t hits[ 3UL ] = {
    { .rule_idx = 0U,                .idx_off = 0U, .idx_len = 2U, ._pad = 0U },
    { .rule_idx = 1U,                .idx_off = 2U, .idx_len = 1U, ._pad = 0U },
    { .rule_idx = FD_ARBFILTER_KEY_RULE_NONE, .idx_off = 0U, .idx_len = 0U, ._pad = 0U },
  };
  uchar indices[ 3UL ] = { 0U, 1U, 2U };

  fd_arbnotify_t * rec = fd_arbnotify_fill(
      (fd_arbnotify_t *)rec_mem,
      42UL, 7UL, 3UL, 5U, 99U,
      (ushort)( FD_ARBFILTER_BIT_PROG_PREFIX|FD_ARBFILTER_BIT_PFX_MISS ),
      sig,
      (uchar const *)keys, 3UL,
      indices, 3UL,
      hits, 2UL,
      rules, 2UL, 0 );

  FD_TEST( rec==(fd_arbnotify_t *)rec_mem );
  FD_TEST( rec->slot==42UL && rec->bank_seq==7UL && rec->order_key==3UL );
  FD_TEST( rec->accdb_fork_id==5U && rec->accdb_generation==99U );
  FD_TEST( rec->matched==( FD_ARBFILTER_BIT_PROG_PREFIX|FD_ARBFILTER_BIT_PFX_MISS ) );
  FD_TEST( rec->key_cnt==3U && rec->idx_cnt==3U && rec->hit_cnt==2U && rec->rule_cnt==2U );
  FD_TEST( rec->flags==0U );
  FD_TEST( !memcmp( rec->sig, sig, 64UL ) );
  for( ulong i=0UL; i<3UL; i++ ) {
    FD_TEST( !memcmp( rec->keys[ i ], keys[ i ], 32UL ) );
    FD_TEST( rec->indices[ i ]==indices[ i ] );
  }
  FD_TEST( rec->hits[ 0 ].rule_idx==0U && rec->hits[ 0 ].idx_off==0U && rec->hits[ 0 ].idx_len==2U );
  FD_TEST( rec->hits[ 1 ].rule_idx==1U && rec->hits[ 1 ].idx_off==2U && rec->hits[ 1 ].idx_len==1U );
  FD_TEST( !memcmp( rec->rules[ 0 ].program, rules[ 0 ].program, 32UL ) );
  FD_TEST( rec->rules[ 1 ].pfx_len==rules[ 1 ].pfx_len );

  /* 尾部未用到的槽必须是 0：读者按条数截断，但记录在环上会被整体拷贝，残留字节
     没有任何意义却会误导人工排查。 */
  for( ulong i=3UL; i<FD_ARBNOTIFY_KEY_MAX; i++ ) {
    for( ulong b=0UL; b<32UL; b++ ) FD_TEST( rec->keys[ i ][ b ]==0U );
  }
  for( ulong i=3UL; i<FD_ARBNOTIFY_IDX_MAX; i++ ) FD_TEST( rec->indices[ i ]==0U );
  for( ulong i=2UL; i<FD_ARBNOTIFY_HIT_MAX; i++ ) {
    FD_TEST( rec->hits[ i ].idx_len==0U && rec->hits[ i ].idx_off==0U );
  }
  for( ulong i=2UL; i<FD_ARBNOTIFY_RULE_MAX; i++ ) {
    FD_TEST( rec->rules[ i ].pfx_len==0U );
    FD_TEST( rec->rules[ i ].program[ 0 ]==0U );
  }

  /* 实例的引用段越界、规则下标越界：按有效区截断，归属降级成 NONE，不写越界。 */
  fd_arbfilter_hit_t bad[ 1UL ] = {
    { .rule_idx = 9U, .idx_off = 2U, .idx_len = 9U, ._pad = 0U },
  };
  rec = fd_arbnotify_fill( rec,
                           1UL, 1UL, 1UL, 1U, 1U, 0U,
                           NULL,
                           (uchar const *)keys, 3UL,
                           indices, 3UL,
                           bad, 1UL,
                           rules, 1UL, 0 );
  FD_TEST( rec->hits[ 0 ].rule_idx==FD_ARBFILTER_KEY_RULE_NONE );
  FD_TEST( rec->hits[ 0 ].idx_off==2U && rec->hits[ 0 ].idx_len==1U );

  /* 超过容量：截断并置位，不拆分、不丢字段。 */
  rec = fd_arbnotify_fill( rec,
                           1UL, 1UL, 1UL, 1U, 1U, 0U,
                           NULL,
                           (uchar const *)keys, FD_ARBNOTIFY_KEY_MAX+2UL,
                           indices, FD_ARBNOTIFY_IDX_MAX+2UL,
                           hits, FD_ARBNOTIFY_HIT_MAX+2UL,
                           rules, FD_ARBNOTIFY_RULE_MAX+2UL, 0 );
  FD_TEST( rec->key_cnt==FD_ARBNOTIFY_KEY_MAX );
  FD_TEST( rec->idx_cnt==FD_ARBNOTIFY_IDX_MAX-1UL );   /* 计数字段是 uchar */
  FD_TEST( rec->hit_cnt==FD_ARBNOTIFY_HIT_MAX );
  FD_TEST( rec->rule_cnt==FD_ARBNOTIFY_RULE_MAX );
  FD_TEST( rec->flags&FD_ARBNOTIFY_FLAG_TRUNCATED );
  /* sig 为 NULL 时签名区写全 0。 */
  for( ulong i=0UL; i<64UL; i++ ) FD_TEST( rec->sig[ i ]==0U );

  /* 四张表的指针为 NULL 时按空列表处理。 */
  rec = fd_arbnotify_fill( rec, 0UL, 0UL, 0UL, 0U, 0U, 0U, NULL,
                           NULL, 5UL, NULL, 5UL, NULL, 5UL, NULL, 5UL, 0 );
  FD_TEST( rec->key_cnt==0U && rec->idx_cnt==0U && rec->hit_cnt==0U && rec->rule_cnt==0U );
  FD_TEST( rec->flags==0U );
}

/* test_probe_bound 钉住「未命中查询的探测格数有界」：装载率 0.5 时线性探测
   的期望探测次数约 2.5 格，最坏情况下也会被空槽截断。界取宽一些（32 格），
   只防回归到「扫完整张表」。 */

static void
test_probe_bound( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar keys[ FD_ARBFILTER_ACCT_ENTRY_MAX ][ 32UL ];
  for( ulong i=0UL; i<FD_ARBFILTER_ACCT_ENTRY_MAX; i++ ) test_key( keys[ i ], i, 17U );
  FD_TEST( fd_arbfilter_acct_set( f, FD_ARBFILTER_ACCT_ENTRY_MAX, (uchar const (*)[32UL])keys )==0 );

  ulong mask   = f->acct_mask;
  ulong worst  = 0UL;
  ulong total  = 0UL;
  for( ulong i=0UL; i<4096UL; i++ ) {
    uchar key[ 32UL ];
    test_key( key, 100000UL+i, 17U );
    ulong probes = 0UL;
    FD_TEST( arbfilter_acct_find( f->acct, mask, key, &probes )==ULONG_MAX );
    if( probes>worst ) worst = probes;
    total += probes;
  }
  FD_TEST( worst<=32UL );
  FD_TEST( total<=4096UL*8UL ); /* 平均远低于 8 格 */

  /* 装载率上限是探测有界的唯一依据，不能放宽。 */
  FD_TEST( FD_ARBFILTER_ACCT_ENTRY_MAX*2UL<=FD_ARBFILTER_ACCT_SLOT_MAX );
  FD_TEST( FD_ARBFILTER_PROG_ENTRY_MAX*2UL<=FD_ARBFILTER_PROG_SLOT_MAX );
}

/* test_stuck_writer 模拟「写方持有写权限时崩溃」：序号停在奇数，读方按
   未命中返回，不会无限自旋。 */

static void
test_stuck_writer( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar keys[ 2UL ][ 32UL ];
  test_key( keys[ 0 ], 1UL, 19U );
  test_key( keys[ 1 ], 2UL, 19U );
  FD_TEST( fd_arbfilter_acct_set( f, 2UL, (uchar const (*)[32UL])keys )==0 );
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 0 ] )!=ULONG_MAX );

  f->version = 1UL; /* 写方崩溃留下的奇数序号 */
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 0 ] )==ULONG_MAX );
  FD_TEST( fd_arbfilter_prog_idx( f, keys[ 0 ] )==ULONG_MAX );
  f->version = 2UL; /* 恢复稳定 */
  FD_TEST( fd_arbfilter_acct_idx( f, keys[ 0 ] )!=ULONG_MAX );
}

#if FD_HAS_THREADS

/* test_writer_exclusion 用两个线程同时整表替换程序表，验证 CAS 互斥：并发
   写入不会交错成半套配置。两个线程各装一种形状（1 个程序挂 1 条前缀 vs
   1 个程序挂 3 条前缀），结束后检查「程序表项的前缀坐标落在前缀区之内、且
   各表项前缀条数与 pfx_cnt 自洽」。交错写入会打破这条不变量。 */

struct test_writer_arg {
  fd_arbfilter_shmem_t * f;
  ulong                  pfx_cnt;
  ulong                  iters;
  int                    fail;
};

static void *
test_writer_thread( void * _arg ) {
  struct test_writer_arg * arg = (struct test_writer_arg *)_arg;

  uchar key[ 32UL ];
  test_key( key, arg->pfx_cnt, 23U );

  fd_arbfilter_prog_ent_t ent[ 1UL ];
  memset( ent, 0, sizeof(ent) );
  memcpy( ent[ 0 ].key, key, 32UL );
  ent[ 0 ].pfx_cnt = (uchar)arg->pfx_cnt;
  for( ulong j=0UL; j<arg->pfx_cnt; j++ ) ent[ 0 ].pfx_len[ j ] = (uchar)( j+1UL );

  for( ulong i=0UL; i<arg->iters; i++ ) {
    if( FD_UNLIKELY( fd_arbfilter_prog_set( arg->f, 1UL, ent ) ) ) { arg->fail = 1; return NULL; }
  }
  return NULL;
}

static void
test_writer_exclusion( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  struct test_writer_arg a = { .f = f, .pfx_cnt = 1UL, .iters = 4096UL, .fail = 0 };
  struct test_writer_arg b = { .f = f, .pfx_cnt = 3UL, .iters = 4096UL, .fail = 0 };

  pthread_t ta, tb;
  FD_TEST( !pthread_create( &ta, NULL, test_writer_thread, &a ) );
  FD_TEST( !pthread_create( &tb, NULL, test_writer_thread, &b ) );
  FD_TEST( !pthread_join( ta, NULL ) );
  FD_TEST( !pthread_join( tb, NULL ) );
  FD_TEST( !a.fail && !b.fail );

  /* 稳定状态：序号为偶数，且表与前缀区自洽。 */
  FD_TEST( !( f->version & 1UL ) );
  ulong pfx_total = 0UL;
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_SLOT_MAX; i++ ) {
    if( !f->prog[ i ].used ) continue;
    FD_TEST( (ulong)f->prog[ i ].pfx_off + (ulong)f->prog[ i ].pfx_cnt <= FD_ARBFILTER_PFX_MAX );
    pfx_total += (ulong)f->prog[ i ].pfx_cnt;
  }
  FD_TEST( pfx_total==f->pfx_cnt );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt==1UL || f->pfx_cnt==3UL );
}

#endif /* FD_HAS_THREADS */

/* ---------------------------------------------------------------- */
/* 微基准（`test_arbfilter bench`）                                   */
/* ---------------------------------------------------------------- */

/* bench_collect 量三种典型交易走完判定的耗时：

     miss      只有无关程序、没有任何热账户 → 一次指令探测后返回
     prog_hit  指令的 program + 前缀命中 → 每条指令一次程序表探测
     acct_hit  程序表未命中，账户表对一个可提交账户命中 → 多一次账户表探测

   热路径上绝大多数交易走 miss，因此这个数才是 exec tile 的常态代价。 */

static void
bench_collect( void * mem ) {
  enum { PROG_CNT = 64UL, ACCT_CNT = 512UL, ACC_TOTAL = 20UL, LOOKUPS = 200000UL };

  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar pfx1[ 1UL ] = { 0x07U };
  fd_arbfilter_prog_ent_t prog_ents[ PROG_CNT ];
  uchar                   prog_key [ PROG_CNT ][ 32UL ];
  for( ulong i=0UL; i<PROG_CNT; i++ ) {
    test_key( prog_key[ i ], 300UL+i, 151U );
    test_prog_ent( &prog_ents[ i ], prog_key[ i ], 1U, pfx1 );
  }
  FD_TEST( fd_arbfilter_prog_set( f, PROG_CNT, prog_ents )==0 );

  uchar acct_key[ ACCT_CNT ][ 32UL ];
  for( ulong i=0UL; i<ACCT_CNT; i++ ) test_key( acct_key[ i ], 400UL+i, 151U );
  FD_TEST( fd_arbfilter_acct_set( f, ACCT_CNT, (uchar const (*)[32UL])acct_key )==0 );

  uchar accs[ ACC_TOTAL ][ 32UL ];
  for( ulong i=0UL; i<ACC_TOTAL; i++ ) test_key( accs[ i ], 500UL+i, 151U );

  uchar writable[ ACC_TOTAL ];
  uchar touched [ ACC_TOTAL ];
  uchar acquired[ ACC_TOTAL ];
  memset( writable, 0, sizeof(writable) );
  memset( touched,  0, sizeof(touched ) );
  memset( acquired, 0, sizeof(acquired) );
  for( ulong i=0UL; i<4UL; i++ ) { writable[ i ]=1U; touched[ i ]=1U; acquired[ i ]=1U; }

  fd_txn_instr_trace_t trace[ 2UL ];
  fd_arbfilter_rule_t  rules[ FD_ARBNOTIFY_RULE_MAX ];
  uchar                keys [ FD_ARBNOTIFY_KEY_MAX ][ 32UL ];
  ulong                rule_cnt, key_cnt;

  uchar d7[ 1UL ] = { 0x07U };
  uchar d8[ 1UL ] = { 0x08U };

  static char const * names[ 3UL ] = { "miss", "prog_hit", "acct_hit" };
  for( ulong scenario=0UL; scenario<3UL; scenario++ ) {
    /* 每个场景重装一遍账户 [1]/[2]，让它们分别是「关注程序」「热账户」。 */
    test_key( accs[ 1 ], 600UL, 151U );
    test_key( accs[ 2 ], 601UL, 151U );
    ulong trace_cnt = 2UL;
    if( scenario==1UL ) { memcpy( accs[ 1 ], prog_key[ 3 ], 32UL ); test_trace( &trace[ 0 ], 1UL, 1U, d7 ); }
    else                { memcpy( accs[ 1 ], prog_key[ 3 ], 32UL ); test_trace( &trace[ 0 ], 1UL, 1U, d8 ); }
    test_trace( &trace[ 1 ], 0UL, 1U, d8 );
    if( scenario==2UL ) memcpy( accs[ 2 ], acct_key[ 7 ], 32UL );

    ulong bits = fd_arbfilter_collect( f, (uchar const *)accs, ACC_TOTAL,
                                      writable, touched, acquired, 1,
                                      trace, trace_cnt, 0,
                                      rules, &rule_cnt, FD_ARBNOTIFY_RULE_MAX,
                                      keys, &key_cnt, FD_ARBNOTIFY_KEY_MAX,
                                      NULL, NULL, 0UL,
                                      NULL, NULL, 0UL,
                                      NULL );
    FD_TEST( bits!=0UL );

    struct timespec t0, t1;
    clock_gettime( CLOCK_MONOTONIC, &t0 );
    for( ulong n=0UL; n<LOOKUPS; n++ ) {
      fd_arbfilter_collect( f, (uchar const *)accs, ACC_TOTAL,
                           writable, touched, acquired, 1,
                           trace, trace_cnt, 0,
                           rules, &rule_cnt, FD_ARBNOTIFY_RULE_MAX,
                           keys, &key_cnt, FD_ARBNOTIFY_KEY_MAX,
                           NULL, NULL, 0UL,
                           NULL, NULL, 0UL,
                           NULL );
    }
    clock_gettime( CLOCK_MONOTONIC, &t1 );

    double ns = ( (double)( t1.tv_sec - t0.tv_sec )*1e9 + (double)( t1.tv_nsec - t0.tv_nsec ) ) / (double)LOOKUPS;
    FD_LOG_NOTICE(( "BENCH collect %-9s %7.2f ns/交易（%lu 个账户、%lu 条指令）",
                    names[ scenario ], ns, (ulong)ACC_TOTAL, trace_cnt ));
  }
}

/* bench_pfx 量「命中程序的规则扫描」这一项的代价：同一个程序挂 n 条规则，
   指令数据只在最后一条命中（最坏情况必须扫完整个窗口），n 取 1 / 8 / 32 / 64；
   另配一条全不命中的形状（扫满窗口后返回 0）。每形状多轮取最小值，同时报
   每次查询与每条规则的纳秒。

   把 FD_ARBFILTER_PFX_PER_PROG_MAX 抬到 32、再抬到 64 之后，这是唯一变贵的热
   路径：扫描窗口 8 条 = 192 字节、32 条 = 768 字节、64 条 = 1536 字节，都在
   L1 内，代价因此接近线性而不是跳变。改这个上限时必须重跑本基准。 */

static void
bench_pfx( void * mem ) {
  enum { LOOKUPS = 2000000UL, ROUNDS = 7UL };

  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  ulong        counts[ 4UL ] = { 1UL, 8UL, 32UL, FD_ARBFILTER_PFX_PER_PROG_MAX };
  volatile ulong sink = 0UL;

  for( ulong c=0UL; c<4UL; c++ ) {
    ulong n = counts[ c ];

    uchar key[ 32UL ];
    test_key( key, 900UL+n, 61U );
    fd_arbfilter_prog_ent_t ent[ 1UL ];
    memset( ent, 0, sizeof(ent) );
    memcpy( ent[ 0 ].key, key, 32UL );
    ent[ 0 ].pfx_cnt = (uchar)n;
    for( ulong j=0UL; j<n; j++ ) {
      ent[ 0 ].pfx_len   [ j ]    = 1U;
      ent[ 0 ].pfx_data  [ j ][0] = (uchar)j;
      ent[ 0 ].pfx_bitmap[ j ]    = 1UL<<0;
    }
    FD_TEST( fd_arbfilter_prog_set( f, 1UL, ent )==0 );
    ulong slot = fd_arbfilter_prog_idx( f, key );
    FD_TEST( slot!=ULONG_MAX );
    fd_arbfilter_prog_t const * prog = &f->prog[ slot ];

    for( ulong miss=0UL; miss<2UL; miss++ ) {
      uchar data[ 1UL ] = { miss ? 0xffU : (uchar)( n-1UL ) };
      double best = 0.0;
      for( ulong r=0UL; r<ROUNDS; r++ ) {
        struct timespec t0, t1;
        clock_gettime( CLOCK_MONOTONIC, &t0 );
        for( ulong i=0UL; i<LOOKUPS; i++ ) {
          fd_arbfilter_pfx_t const * hit = NULL;
          sink += (ulong)arbfilter_pfx_match( f, prog, data, 1UL, &hit );
        }
        clock_gettime( CLOCK_MONOTONIC, &t1 );
        double ns = ( (double)( t1.tv_sec - t0.tv_sec )*1e9 + (double)( t1.tv_nsec - t0.tv_nsec ) ) / (double)LOOKUPS;
        if( !r || ns<best ) best = ns;
      }
      FD_LOG_NOTICE(( "BENCH pfx %-4s %6.2f ns/查询  %5.2f ns/规则（%lu 条规则）",
                      miss ? "miss" : "last", best, best/(double)n, n ));
    }
  }
  FD_LOG_NOTICE(( "BENCH pfx sink %lu", (ulong)sink ));
}

int
main( int     argc,
      char ** argv ) {
  fd_boot( &argc, &argv );

  /* 微基准不依赖工作区，单独一条路径，不进 CI 的常规执行。 */
  if( argc>1 && !strcmp( argv[ 1 ], "bench" ) ) {
    static uchar bench_mem[ 1UL<<20 ] __attribute__((aligned(4096)));
    memset( bench_mem, 0, sizeof(bench_mem) );
    bench_collect( bench_mem );
    bench_pfx( bench_mem );
    fd_halt();
    return 0;
  }

  char const * _page_sz = fd_env_strip_cmdline_cstr ( &argc, &argv, "--page-sz",  NULL, "gigantic"               );
  ulong        page_cnt = fd_env_strip_cmdline_ulong( &argc, &argv, "--page-cnt", NULL, 1UL                      );
  ulong        numa_idx = fd_env_strip_cmdline_ulong( &argc, &argv, "--numa-idx", NULL, fd_shmem_numa_idx( 0UL ) );

  fd_wksp_t * wksp = fd_wksp_new_anonymous( fd_cstr_to_shmem_page_sz( _page_sz ), page_cnt, fd_shmem_cpu_idx( numa_idx ), "wksp", 0UL );
  FD_TEST( wksp );

  void * mem = fd_wksp_alloc_laddr( wksp, fd_arbfilter_align(), fd_arbfilter_footprint(), 1UL );
  FD_TEST( mem );

  test_new_join        ( mem );
  test_prog_set        ( mem );
  test_prog_set_pfx_pool( mem );
  test_acct_set        ( mem );
  test_pfx_match       ( mem );
  test_match           ( mem );
  test_match_acc_fallback( mem );
  test_collect_prog_bitmap( mem );
  test_collect_same_rule_twice( mem );
  test_collect_rules_full( mem );
  test_collect_acc_keys( mem );
  test_collect_many_accounts( mem );
  test_notify_fill     ( );
  test_probe_bound     ( mem );
  test_stuck_writer    ( mem );
#if FD_HAS_THREADS
  test_writer_exclusion( mem );
#endif
  fd_wksp_free_laddr( mem );
  fd_wksp_delete_anonymous( wksp );

  FD_LOG_NOTICE(( "pass" ));
  fd_halt();
  return 0;
}
