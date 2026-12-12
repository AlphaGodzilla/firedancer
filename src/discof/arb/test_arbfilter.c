#include "fd_arbfilter.h"
#include "fd_arbnotify.h"

#include <string.h>
#include <time.h>
#if FD_HAS_THREADS
#include <pthread.h>
#endif

/* 本文件验证 arbfilter 的「程序 → 指令前缀 → 三个位号」配置表、seqlock 序号与
   判定结果，以及命中通知记录的三元组累积。所有用例共用一块从工作区分配的内存
   区域，每个用例自己 new 一遍把它格式化。 */

/* test_key 把序号 i 写成一个可辨认的 32 字节 key。salt 与 i 都参与，相邻 key
   因此不会在探针链上意外撞成同一个。 */

static void
test_key( uchar * key,
          ulong   i,
          uchar   salt ) {
  memset( key, 0, 32UL );
  key[ 0 ]  = (uchar)i;
  key[ 1 ]  = (uchar)(i>>8);
  key[ 2 ]  = salt;
  key[ 31 ] = (uchar)(i*salt+1UL);
}

/* test_check_version 断言序号处于稳定状态（偶数），并且比上一次观察到的序号
   大。写方每次替换配置表都应该让序号前进 2。 */

static ulong
test_check_version( fd_arbfilter_shmem_t const * f,
                    ulong                        prev ) {
  ulong ver = f->version;
  FD_TEST( !( ver & 1UL ) );    /* 稳定 */
  FD_TEST( ver>prev );          /* 单调递增 */
  FD_TEST( !( (ver-prev) & 1UL ) );
  return ver;
}

/* test_ent 拼一条程序表输入项：一个程序 id 加一条规则（前缀 + 三个位号）。 */

static void
test_ent( fd_arbfilter_prog_ent_t * ent,
          uchar const *             key,
          uchar                     len,
          uchar const *             pfx,
          uchar                     pool_idx,
          uchar                     mint0_idx,
          uchar                     mint1_idx ) {
  memset( ent, 0, sizeof(*ent) );
  memcpy( ent->key, key, 32UL );
  FD_TEST( len>=1U && len<=FD_ARBFILTER_PFX_SZ_MAX );
  ent->pfx_cnt        = 1U;
  ent->pfx_len[ 0 ]   = len;
  memcpy( ent->pfx_data[ 0 ], pfx, (ulong)len );
  ent->pool_idx [ 0 ] = pool_idx;
  ent->mint0_idx[ 0 ] = mint0_idx;
  ent->mint1_idx[ 0 ] = mint1_idx;
}

/* test_ent_rule 在一条输入项里追加一条规则（前缀 + 三个位号），用于「单程序多
   条规则」的用例。 */

static void
test_ent_rule( fd_arbfilter_prog_ent_t * ent,
               ulong                     j,
               uchar                     len,
               uchar const *             pfx,
               uchar                     pool_idx,
               uchar                     mint0_idx,
               uchar                     mint1_idx ) {
  FD_TEST( j<FD_ARBFILTER_PFX_PER_PROG_MAX );
  FD_TEST( len>=1U && len<=FD_ARBFILTER_PFX_SZ_MAX );
  ent->pfx_len   [ j ] = len;
  ent->pool_idx  [ j ] = pool_idx;
  ent->mint0_idx [ j ] = mint0_idx;
  ent->mint1_idx [ j ] = mint1_idx;
  memcpy( ent->pfx_data[ j ], pfx, (ulong)len );
  ent->pfx_cnt = (uchar)( j+1UL );
}

/* ---------------------------------------------------------------- */

/* test_new_join 验证格式化与 join：magic、序号、空表计数、错误输入被拒。 */

static void
test_new_join( void * mem ) {
  FD_TEST( fd_arbfilter_new( NULL )==NULL );
  FD_TEST( fd_arbfilter_join( NULL )==NULL );
  FD_TEST( fd_arbfilter_new( (void *)((ulong)mem+64UL) )==NULL ); /* 未对齐 */

  void * shmem = fd_arbfilter_new( mem );
  FD_TEST( shmem );
  FD_TEST( fd_arbfilter_join( shmem ) );

  fd_arbfilter_shmem_t * f = fd_arbfilter_join( shmem );
  FD_TEST( f->magic    ==FD_ARBFILTER_MAGIC );
  FD_TEST( f->version  ==0UL );
  FD_TEST( f->prog_mask==FD_ARBFILTER_PROG_SLOT_MAX-1UL );
  FD_TEST( f->prog_cnt ==0UL );
  FD_TEST( f->pfx_cnt  ==0UL );
  FD_TEST( f->stat_prog   ==0UL );
  FD_TEST( f->stat_trunc  ==0UL );
  FD_TEST( f->stat_hit_oor==0UL );
  FD_TEST( f->stat_txnfail==0UL );

  /* 空表：任何指令都不命中。 */
  uchar prog[ 32UL ];
  uchar data[ 8UL ] = { 0 };
  test_key( prog, 1UL, 3U );
  fd_arbfilter_pfx_t pfx;
  FD_TEST( !arbfilter_match( f, prog, data, 8UL, &pfx ) );

  /* magic 不符时 join 拒绝，不带着错位字段继续跑。 */
  f->magic = 0UL;
  FD_TEST( fd_arbfilter_join( shmem )==NULL );
  f->magic = FD_ARBFILTER_MAGIC;
  FD_TEST( fd_arbfilter_join( shmem ) );
}

/* test_prog_set 验证整表替换：程序计数、规则区落位、重复程序 id 首个生效、序号
   前进。 */

static void
test_prog_set( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar key_a[ 32UL ], key_b[ 32UL ];
  test_key( key_a, 11UL, 7U );
  test_key( key_b, 12UL, 7U );

  uchar pfx_a[ 8UL ] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4 };
  uchar pfx_b[ 8UL ] = { 0x11, 0x22, 0x33, 0x44, 5, 6, 7, 8 };

  fd_arbfilter_prog_ent_t ent[ 2UL ];
  test_ent( &ent[ 0 ], key_a, 4U, pfx_a, 3U, 4U, 7U );
  test_ent( &ent[ 1 ], key_b, 2U, pfx_b, 0U, 6U, 9U );

  FD_TEST( !fd_arbfilter_prog_set( f, 2UL, ent ) );
  ulong ver = test_check_version( f, 0UL );
  FD_TEST( f->prog_cnt==2UL );
  FD_TEST( f->pfx_cnt ==2UL );

  ulong slot_a = fd_arbfilter_prog_idx( f, key_a );
  ulong slot_b = fd_arbfilter_prog_idx( f, key_b );
  FD_TEST( slot_a!=ULONG_MAX );
  FD_TEST( slot_b!=ULONG_MAX );
  FD_TEST( slot_a!=slot_b );

  fd_arbfilter_prog_t const * prog_a = &f->prog[ slot_a ];
  fd_arbfilter_pfx_t  const * pfx   = &f->pfx[ prog_a->pfx_off ];
  FD_TEST( prog_a->pfx_cnt==1U );
  FD_TEST( pfx->len      ==4U );
  FD_TEST( pfx->pool_idx ==3U );
  FD_TEST( pfx->mint0_idx==4U );
  FD_TEST( pfx->mint1_idx==7U );
  FD_TEST( fd_memeq( pfx->pfx, pfx_a, 4UL ) ); /* 只比 len 个字节 */

  /* 重复的程序 id：首个出现的那组规则生效，第二个被忽略。 */
  fd_arbfilter_prog_ent_t dup[ 2UL ];
  test_ent( &dup[ 0 ], key_a, 1U, pfx_a, 1U, 2U, 3U );
  test_ent( &dup[ 1 ], key_a, 8U, pfx_b, 9U, 9U, 9U );
  FD_TEST( !fd_arbfilter_prog_set( f, 2UL, dup ) );
  ver = test_check_version( f, ver );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt ==1UL );
  pfx = &f->pfx[ f->prog[ fd_arbfilter_prog_idx( f, key_a ) ].pfx_off ];
  FD_TEST( pfx->len==1U );
  FD_TEST( pfx->pool_idx==1U );

  /* 空请求清空整表。 */
  FD_TEST( !fd_arbfilter_prog_set( f, 0UL, NULL ) );
  test_check_version( f, ver );
  FD_TEST( f->prog_cnt==0UL );
  FD_TEST( f->pfx_cnt ==0UL );
  FD_TEST( fd_arbfilter_prog_idx( f, key_a )==ULONG_MAX );
}

/* test_prog_set_validate 覆盖全部拒绝条件：每一种都必须让整次请求失败、表保持
   原样（不留半套配置）。 */

static void
test_prog_set_validate( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar key[ 32UL ];
  test_key( key, 21UL, 9U );
  uchar pfx[ 8UL ] = { 1, 2, 3, 4, 5, 6, 7, 8 };

  fd_arbfilter_prog_ent_t good;
  test_ent( &good, key, 8U, pfx, 254U, 0U, 254U );
  FD_TEST( !fd_arbfilter_prog_set( f, 1UL, &good ) ); /* 254 是合法位号的上界 */
  ulong ver = test_check_version( f, 0UL );

  fd_arbfilter_prog_ent_t bad;
  memset( &bad, 0, sizeof(bad) );
  memcpy( bad.key, key, 32UL );

  /* 条目数超过可配置程序上限。 */
  static fd_arbfilter_prog_ent_t many[ FD_ARBFILTER_PROG_ENTRY_MAX+1UL ];
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX+1UL; i++ ) {
    uchar k[ 32UL ];
    test_key( k, 100UL+i, 9U );
    test_ent( &many[ i ], k, 1U, pfx, 0U, 0U, 0U );
  }
  FD_TEST( fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX+1UL, many )==-1 );

  /* pfx_cnt 为 0。 */
  bad = good;
  bad.pfx_cnt = 0U;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );

  /* pfx_cnt 超过单程序上限。 */
  bad = good;
  bad.pfx_cnt = (uchar)( FD_ARBFILTER_PFX_PER_PROG_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );

  /* 前缀长度为 0 与超过上限。 */
  bad = good;
  bad.pfx_len[ 0 ] = 0U;
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );
  bad = good;
  bad.pfx_len[ 0 ] = (uchar)( FD_ARBFILTER_PFX_SZ_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );

  /* 三个位号各自越界（> FD_ARBFILTER_POSITION_MAX）。 */
  bad = good;
  bad.pool_idx[ 0 ] = (uchar)( FD_ARBFILTER_POSITION_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );
  bad = good;
  bad.mint0_idx[ 0 ] = (uchar)( FD_ARBFILTER_POSITION_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );
  bad = good;
  bad.mint1_idx[ 0 ] = (uchar)( FD_ARBFILTER_POSITION_MAX+1UL );
  FD_TEST( fd_arbfilter_prog_set( f, 1UL, &bad )==-1 );

  /* 失败的请求一个字节都不写：序号没动，表还是那条合法配置。 */
  FD_TEST( f->version==ver );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt ==1UL );
  FD_TEST( fd_arbfilter_prog_idx( f, key )!=ULONG_MAX );
}

/* test_prog_set_pfx_pool 钉住规则区容量这一维：一个程序挂满
   FD_ARBFILTER_PFX_PER_PROG_MAX 条规则、所有程序条目都装满时仍装得下，且每条
   规则的位号按提交顺序落位。 */

static void
test_prog_set_pfx_pool( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  static fd_arbfilter_prog_ent_t ent[ FD_ARBFILTER_PROG_ENTRY_MAX ];
  uchar pfx[ 8UL ] = { 0x5a, 0, 0, 0, 0, 0, 0, 0 };
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    uchar k[ 32UL ];
    test_key( k, 200UL+i, 13U );
    test_ent( &ent[ i ], k, 1U, pfx, 0U, 0U, 0U );
    for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
      uchar p[ 8UL ] = { (uchar)j, (uchar)(i>>8), (uchar)i, 0, 0, 0, 0, 0 };
      uchar m0 = (uchar)(  j          & 0x7fUL );
      uchar m1 = (uchar)( (j+1UL)     & 0x7fUL );
      test_ent_rule( &ent[ i ], j, 3U, p, (uchar)( j & 0x3fUL ), m0, m1 );
    }
  }

  FD_TEST( !fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX, ent ) );
  FD_TEST( f->prog_cnt==FD_ARBFILTER_PROG_ENTRY_MAX );
  FD_TEST( f->pfx_cnt ==FD_ARBFILTER_PFX_MAX );

  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    ulong slot = fd_arbfilter_prog_idx( f, ent[ i ].key );
    FD_TEST( slot!=ULONG_MAX );
    fd_arbfilter_prog_t const * prog = &f->prog[ slot ];
    FD_TEST( prog->pfx_cnt==FD_ARBFILTER_PFX_PER_PROG_MAX );
    FD_TEST( (ulong)prog->pfx_off+(ulong)prog->pfx_cnt<=FD_ARBFILTER_PFX_MAX );
    for( ulong j=0UL; j<(ulong)prog->pfx_cnt; j++ ) {
      fd_arbfilter_pfx_t const * p = &f->pfx[ (ulong)prog->pfx_off+j ];
      FD_TEST( p->len      ==3U );
      FD_TEST( p->pool_idx == ent[ i ].pool_idx [ j ] );
      FD_TEST( p->mint0_idx== ent[ i ].mint0_idx[ j ] );
      FD_TEST( p->mint1_idx== ent[ i ].mint1_idx[ j ] );
      FD_TEST( fd_memeq( p->pfx, ent[ i ].pfx_data[ j ], 3UL ) );
    }
  }
}

/* test_match 覆盖判定本身：程序不在表里、前缀命中/不中、前缀长度与指令数据长度
   的关系、同程序多条规则里只有一条中、位号原样带出。 */

static void
test_match( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar key[ 32UL ], other[ 32UL ];
  test_key( key,   31UL, 5U );
  test_key( other, 32UL, 5U );

  /* 一个程序挂三条规则：8 字节判别符、1 字节判别符，以及一条与前者共享前 4 字节
     但第 5 字节不同的。 */
  fd_arbfilter_prog_ent_t ent;
  memset( &ent, 0, sizeof(ent) );
  memcpy( ent.key, key, 32UL );

  uchar p8[ 8UL ] = { 0xf8, 0xc6, 0x9e, 0x91, 0xe1, 0x75, 0x87, 0xc8 };
  uchar p1[ 8UL ] = { 0x07, 0, 0, 0, 0, 0, 0, 0 };
  uchar p8b[ 8UL ]= { 0xf8, 0xc6, 0x9e, 0x91, 0x00, 0x00, 0x00, 0x00 };

  test_ent( &ent, key, 8U, p8, 0U, 6U, 7U );
  test_ent_rule( &ent, 1UL, 1U, p1,  1U, 2U, 3U );
  test_ent_rule( &ent, 2UL, 5U, p8b, 4U, 5U, 6U );
  FD_TEST( !fd_arbfilter_prog_set( f, 1UL, &ent ) );

  fd_arbfilter_pfx_t out;

  /* 程序不在表里：一次探测即未命中。 */
  FD_TEST( !arbfilter_match( f, other, p8, 8UL, &out ) );

  /* 8 字节判别符命中，三个位号原样带出。 */
  FD_TEST( arbfilter_match( f, key, p8, 8UL, &out ) );
  FD_TEST( out.len      ==8U );
  FD_TEST( out.pool_idx ==0U );
  FD_TEST( out.mint0_idx==6U );
  FD_TEST( out.mint1_idx==7U );
  FD_TEST( fd_memeq( out.pfx, p8, 8UL ) );

  /* 指令数据比判别符短：不算命中（前缀必须是真正的开头字节）。 */
  FD_TEST( !arbfilter_match( f, key, p8, 7UL, &out ) );

  /* 指令数据前 5 字节等于第三条规则：命中它而不是第一条。 */
  FD_TEST( arbfilter_match( f, key, p8b, 5UL, &out ) );
  FD_TEST( out.len      ==5U );
  FD_TEST( out.pool_idx ==4U );
  FD_TEST( out.mint0_idx==5U );
  FD_TEST( out.mint1_idx==6U );

  /* 数据更长但前缀相同：仍然命中，比较只看判别符长度。 */
  uchar long_data[ 32UL ];
  memset( long_data, 0xab, sizeof(long_data) );
  memcpy( long_data, p8, 8UL );
  FD_TEST( arbfilter_match( f, key, long_data, sizeof(long_data), &out ) );
  FD_TEST( out.len==8U );

  /* 首字节不符：三条都不中。 */
  uchar miss[ 8UL ] = { 0x00, 0, 0, 0, 0, 0, 0, 0 };
  FD_TEST( !arbfilter_match( f, key, miss, 8UL, &out ) );

  /* 数据长度为 0：所有规则都因 len>data_len 跳过。 */
  FD_TEST( !arbfilter_match( f, key, p8, 0UL, &out ) );
}

/* test_match_last_pfx 让命中落在规则窗口的最后一条：判定必须扫完整个窗口，不
   是只比第一条。 */

static void
test_match_last_pfx( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar key[ 32UL ];
  test_key( key, 41UL, 11U );

  fd_arbfilter_prog_ent_t ent;
  memset( &ent, 0, sizeof(ent) );
  memcpy( ent.key, key, 32UL );
  for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
    uchar p[ 8UL ] = { (uchar)j, (uchar)( j+1UL ), 0, 0, 0, 0, 0, 0 };
    test_ent_rule( &ent, j, 2U, p, (uchar)( j % 200UL ), 254U, 253U );
  }
  FD_TEST( !fd_arbfilter_prog_set( f, 1UL, &ent ) );

  fd_arbfilter_pfx_t out;
  for( ulong j=0UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
    uchar p[ 8UL ] = { (uchar)j, (uchar)( j+1UL ), 0, 0, 0, 0, 0, 0 };
    FD_TEST( arbfilter_match( f, key, p, 2UL, &out ) );
    FD_TEST( out.len      ==2U );
    FD_TEST( out.pool_idx == (uchar)( j % 200UL ) );
    FD_TEST( out.mint0_idx==254U );
    FD_TEST( out.mint1_idx==253U );
  }
  uchar none[ 8UL ] = { 0xfe, 0xfe, 0, 0, 0, 0, 0, 0 };
  FD_TEST( !arbfilter_match( f, key, none, 2UL, &out ) );
}

/* test_probe_bound 钉住装载率上限：程序表装满可配置条目时仍有一半空槽，未命中
   查询因此被空槽截断。 */

static void
test_probe_bound( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar pfx[ 8UL ] = { 0x01, 0, 0, 0, 0, 0, 0, 0 };
  static fd_arbfilter_prog_ent_t ent[ FD_ARBFILTER_PROG_ENTRY_MAX ];
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    uchar k[ 32UL ];
    test_key( k, 300UL+i, 17U );
    test_ent( &ent[ i ], k, 1U, pfx, 0U, 0U, 0U );
  }
  FD_TEST( !fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX, ent ) );

  for( ulong i=0UL; i<4096UL; i++ ) {
    uchar k[ 32UL ];
    test_key( k, 100000UL+i, 17U );
    FD_TEST( fd_arbfilter_prog_idx( f, k )==ULONG_MAX );
  }

  /* 装载率上限是探测有界的唯一依据，不能放宽。 */
  FD_TEST( FD_ARBFILTER_PROG_ENTRY_MAX*2UL<=FD_ARBFILTER_PROG_SLOT_MAX );
}

/* test_stuck_writer 模拟「写方持有写权限时崩溃」：序号停在奇数，读方按未命中
   返回，不会无限自旋。 */

static void
test_stuck_writer( void * mem ) {
  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  uchar key[ 32UL ];
  test_key( key, 51UL, 19U );
  uchar pfx[ 8UL ] = { 0x09, 0, 0, 0, 0, 0, 0, 0 };
  fd_arbfilter_prog_ent_t ent;
  test_ent( &ent, key, 1U, pfx, 0U, 1U, 2U );
  FD_TEST( !fd_arbfilter_prog_set( f, 1UL, &ent ) );

  fd_arbfilter_pfx_t out;
  FD_TEST( arbfilter_match( f, key, pfx, 1UL, &out ) );

  f->version = 1UL; /* 写方崩溃留下的奇数序号 */
  FD_TEST( !arbfilter_match( f, key, pfx, 1UL, &out ) );
  FD_TEST( fd_arbfilter_prog_idx( f, key )==ULONG_MAX );
  f->version = 2UL; /* 恢复稳定 */
  FD_TEST( arbfilter_match( f, key, pfx, 1UL, &out ) );
  FD_TEST( fd_arbfilter_prog_idx( f, key )!=ULONG_MAX );
}

#if FD_HAS_THREADS

/* test_writer_exclusion 用两个线程同时整表替换程序表，验证 CAS 互斥：并发写入
   不会交错成半套配置。两个线程各装一种形状（1 条规则 vs 3 条规则），结束后检
   查「表项的前缀坐标落在规则区之内、且各表项条数与 pfx_cnt 自洽」。 */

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
  for( ulong j=0UL; j<arg->pfx_cnt; j++ ) {
    ent[ 0 ].pfx_len   [ j ] = 1U;
    ent[ 0 ].pfx_data  [ j ][ 0 ] = (uchar)j;
    ent[ 0 ].pool_idx  [ j ] = (uchar)j;
    ent[ 0 ].mint0_idx [ j ] = (uchar)( j+1UL );
    ent[ 0 ].mint1_idx [ j ] = (uchar)( j+2UL );
  }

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

/* test_notify 验证命中记录：定长头落位、三元组按序累积、满 8 条封顶不再写、sig
   与填充字节的写法。 */

static void
test_notify( void ) {
  static fd_arbnotify_t rec __attribute__((aligned(128)));

  uchar sig[ 64UL ];
  memset( sig, 0x5c, sizeof(sig) );

  fd_arbnotify_init( &rec, 1234567UL, 7U, 42U, sig );
  FD_TEST( rec.slot      ==1234567UL );
  FD_TEST( rec.generation==7U );
  FD_TEST( rec.fork_id   ==42U );
  FD_TEST( rec.hit_cnt   ==0U );
  FD_TEST( rec._pad      ==0U );
  FD_TEST( fd_memeq( rec.sig, sig, 64UL ) );

  uchar pool[ 8UL ][ 32UL ];
  uchar mint0[ 8UL ][ 32UL ];
  uchar mint1[ 8UL ][ 32UL ];
  for( ulong i=0UL; i<8UL; i++ ) {
    test_key( pool [ i ], 400UL+i, 31U );
    test_key( mint0[ i ], 500UL+i, 31U );
    test_key( mint1[ i ], 600UL+i, 31U );
  }

  /* 7 条都写进去，顺序与调用顺序一致。 */
  for( ulong i=0UL; i<7UL; i++ )
    FD_TEST( fd_arbnotify_add_hit( rec.hits, &rec.hit_cnt, pool[ i ], mint0[ i ], mint1[ i ] ) );
  FD_TEST( rec.hit_cnt==7U );
  for( ulong i=0UL; i<7UL; i++ ) {
    FD_TEST( fd_memeq( rec.hits[ i ].pool,  pool [ i ], 32UL ) );
    FD_TEST( fd_memeq( rec.hits[ i ].mint0, mint0[ i ], 32UL ) );
    FD_TEST( fd_memeq( rec.hits[ i ].mint1, mint1[ i ], 32UL ) );
  }

  /* 第 8 条仍写得下；第 9 条起被丢弃，hit_cnt 停在 8（「可能不全」）。 */
  FD_TEST( fd_arbnotify_add_hit( rec.hits, &rec.hit_cnt, pool[ 7 ], mint0[ 7 ], mint1[ 7 ] ) );
  FD_TEST( rec.hit_cnt==8U );
  FD_TEST( fd_memeq( rec.hits[ 7 ].pool, pool[ 7 ], 32UL ) );
  FD_TEST( !fd_arbnotify_add_hit( rec.hits, &rec.hit_cnt, pool[ 0 ], mint0[ 0 ], mint1[ 0 ] ) );
  FD_TEST( rec.hit_cnt==8U );
  FD_TEST( fd_memeq( rec.hits[ 7 ].pool, pool[ 7 ], 32UL ) ); /* 第 8 条没被覆盖 */

  /* 重装清回零命中；sig 为 NULL 时签名区全 0。 */
  fd_arbnotify_init( &rec, 9UL, 0U, 0U, NULL );
  FD_TEST( rec.slot==9UL );
  FD_TEST( rec.hit_cnt==0U );
  for( ulong i=0UL; i<64UL; i++ ) FD_TEST( rec.sig[ i ]==0U );
  for( ulong i=0UL; i<FD_ARBNOTIFY_HIT_MAX; i++ )
    for( ulong b=0UL; b<32UL; b++ ) FD_TEST( rec.hits[ i ].pool[ b ]==0U );
}

/* ---------------------------------------------------------------- */
/* 微基准（`test_arbfilter bench`）                                   */
/* ---------------------------------------------------------------- */

/* bench_match 量单条指令判定的两条常态路径与最坏情况：

     miss      程序不在表里：一次哈希探测后返回（绝大多数指令走这里）
     hit       程序 1 条规则，前缀命中
     last      程序 64 条规则，命中落在最后一条（扫满整个窗口）

   每形状多轮取最小值。改 FD_ARBFILTER_PFX_PER_PROG_MAX 或探测策略时必须重跑。 */

static void
bench_match( void * mem ) {
  enum { LOOKUPS = 2000000UL, ROUNDS = 7UL };

  fd_arbfilter_shmem_t * f = fd_arbfilter_join( fd_arbfilter_new( mem ) );
  FD_TEST( f );

  static fd_arbfilter_prog_ent_t ent[ FD_ARBFILTER_PROG_ENTRY_MAX ];
  uchar pfx[ 8UL ] = { 0x07, 0, 0, 0, 0, 0, 0, 0 };
  for( ulong i=0UL; i<FD_ARBFILTER_PROG_ENTRY_MAX; i++ ) {
    uchar k[ 32UL ];
    test_key( k, 700UL+i, 151U );
    test_ent( &ent[ i ], k, 1U, pfx, 0U, 6U, 7U );
    if( i==0UL ) {
      for( ulong j=1UL; j<FD_ARBFILTER_PFX_PER_PROG_MAX; j++ ) {
        uchar p[ 8UL ] = { (uchar)j, 0, 0, 0, 0, 0, 0, 0 };
        test_ent_rule( &ent[ i ], j, 1U, p, 0U, 6U, 7U );
      }
    }
  }
  FD_TEST( !fd_arbfilter_prog_set( f, FD_ARBFILTER_PROG_ENTRY_MAX, ent ) );

  uchar miss_key[ 32UL ];
  test_key( miss_key, 99999UL, 151U );
  uchar last[ 8UL ] = { (uchar)( FD_ARBFILTER_PFX_PER_PROG_MAX-1UL ), 0, 0, 0, 0, 0, 0, 0 };

  uchar const * keys[ 3UL ] = { miss_key, ent[ 0 ].key, ent[ 0 ].key };
  uchar const * data[ 3UL ] = { pfx,      pfx,          last  };
  char const *  names[ 3UL ] = { "miss", "hit", "last" };

  volatile ulong sink = 0UL;
  for( ulong s=0UL; s<3UL; s++ ) {
    fd_arbfilter_pfx_t out;
    FD_TEST( ( s==0UL ) == ( !arbfilter_match( f, keys[ s ], data[ s ], 1UL, &out ) ) );
    double best = 0.0;
    for( ulong r=0UL; r<ROUNDS; r++ ) {
      struct timespec t0, t1;
      clock_gettime( CLOCK_MONOTONIC, &t0 );
      for( ulong i=0UL; i<LOOKUPS; i++ ) {
        fd_arbfilter_pfx_t o;
        sink += (ulong)arbfilter_match( f, keys[ s ], data[ s ], 1UL, &o );
      }
      clock_gettime( CLOCK_MONOTONIC, &t1 );
      double ns = ( (double)( t1.tv_sec - t0.tv_sec )*1e9 + (double)( t1.tv_nsec - t0.tv_nsec ) ) / (double)LOOKUPS;
      if( !r || ns<best ) best = ns;
    }
    FD_LOG_NOTICE(( "BENCH match %-4s %6.2f ns/指令", names[ s ], best ));
  }
  FD_LOG_NOTICE(( "BENCH match sink %lu", (ulong)sink ));
}

int
main( int     argc,
      char ** argv ) {
  fd_boot( &argc, &argv );

  /* 微基准不依赖工作区，单独一条路径，不进 CI 的常规执行。 */
  if( argc>1 && !strcmp( argv[ 1 ], "bench" ) ) {
    static uchar bench_mem[ 1UL<<20 ] __attribute__((aligned(4096)));
    memset( bench_mem, 0, sizeof(bench_mem) );
    bench_match( bench_mem );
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

  test_new_join         ( mem );
  test_prog_set         ( mem );
  test_prog_set_validate( mem );
  test_prog_set_pfx_pool( mem );
  test_match            ( mem );
  test_match_last_pfx   ( mem );
  test_probe_bound      ( mem );
  test_stuck_writer     ( mem );
  test_notify           ( );
#if FD_HAS_THREADS
  test_writer_exclusion ( mem );
#endif
  fd_wksp_free_laddr( mem );
  fd_wksp_delete_anonymous( wksp );

  FD_LOG_NOTICE(( "pass" ));
  fd_halt();
  return 0;
}
