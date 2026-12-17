#include "fd_shdecfilter.h"

#include <string.h>

/* 验证 shdecfilter 的整表替换、程序级/前缀匹配、required program 与非法输入
   拒绝。所有用例共用一块从工作区分配的内存区域。 */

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

static void
test_ent( fd_shdecfilter_prog_ent_t * ent,
          uchar const *              key,
          uchar                      len,
          uchar const *              pfx ) {
  memset( ent, 0, sizeof(*ent) );
  memcpy( ent->key, key, 32UL );
  FD_TEST( len<=FD_SHDECFILTER_PFX_SZ_MAX );
  ent->pfx_cnt      = 1U;
  ent->pfx_len[ 0 ] = len;
  if( len ) memcpy( ent->pfx_data[ 0 ], pfx, (ulong)len );
}

static void
test_new_join( void * mem ) {
  FD_TEST( fd_shdecfilter_new( NULL )==NULL );
  FD_TEST( fd_shdecfilter_join( NULL )==NULL );
  FD_TEST( fd_shdecfilter_new( (void *)((ulong)mem+64UL) )==NULL );

  void * shmem = fd_shdecfilter_new( mem );
  FD_TEST( shmem );
  fd_shdecfilter_shmem_t * f = fd_shdecfilter_join( shmem );
  FD_TEST( f );
  FD_TEST( f->magic     ==FD_SHDECFILTER_MAGIC );
  FD_TEST( f->version   ==0UL );
  FD_TEST( f->prog_mask ==FD_SHDECFILTER_PROG_SLOT_MAX-1UL );
  FD_TEST( f->prog_cnt  ==0UL );
  FD_TEST( f->pfx_cnt   ==0UL );
  FD_TEST( f->req_cnt   ==0UL );

  uchar prog[ 32UL ], data[ 8UL ] = { 0 };
  test_key( prog, 1UL, 3U );
  FD_TEST( !fd_shdecfilter_match( f, prog, data, 8UL ) );

  f->magic = 0UL;
  FD_TEST( fd_shdecfilter_join( shmem )==NULL );
  f->magic = FD_SHDECFILTER_MAGIC;
  FD_TEST( fd_shdecfilter_join( shmem ) );
}

static void
test_set_match( void * mem ) {
  fd_shdecfilter_shmem_t * f = fd_shdecfilter_join( fd_shdecfilter_new( mem ) );
  FD_TEST( f );

  uchar key_a[ 32UL ], key_b[ 32UL ], key_c[ 32UL ];
  test_key( key_a, 11UL, 7U );
  test_key( key_b, 12UL, 7U );
  test_key( key_c, 13UL, 7U );

  uchar pfx_a[ 8UL ] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4 };
  uchar pfx_b[ 8UL ] = { 0x11, 0x22, 0x33, 0x44, 5, 6, 7, 8 };

  fd_shdecfilter_prog_ent_t ent[ 3UL ];
  test_ent( &ent[ 0 ], key_a, 4U, pfx_a );
  test_ent( &ent[ 1 ], key_b, 0U, NULL ); /* 程序级规则 */
  test_ent( &ent[ 2 ], key_c, 2U, pfx_b );

  uchar req[ 32UL ];
  test_key( req, 99UL, 5U );
  FD_TEST( !fd_shdecfilter_set( f, 3UL, ent, 1UL, req ) );
  FD_TEST( !( f->version & 1UL ) );
  FD_TEST( f->prog_cnt==3UL );
  FD_TEST( f->pfx_cnt ==3UL );
  FD_TEST( f->req_cnt ==1UL );

  FD_TEST( fd_shdecfilter_match( f, key_a, pfx_a, 4UL ) );
  FD_TEST( !fd_shdecfilter_match( f, key_a, pfx_b, 2UL ) );
  FD_TEST( !fd_shdecfilter_match( f, key_a, pfx_a, 3UL ) );
  FD_TEST( fd_shdecfilter_match( f, key_b, pfx_b, 2UL ) ); /* len==0 命中任意数据 */
  FD_TEST( fd_shdecfilter_match( f, key_b, NULL, 0UL ) );
  FD_TEST( fd_shdecfilter_match( f, key_c, pfx_b, 2UL ) );
  FD_TEST( !fd_shdecfilter_match( f, key_c, pfx_b, 1UL ) );

  uchar miss[ 32UL ];
  test_key( miss, 77UL, 7U );
  FD_TEST( !fd_shdecfilter_match( f, miss, pfx_a, 4UL ) );

  uchar keys[ 2UL ][ 32UL ];
  memcpy( keys[ 0 ], key_a, 32UL );
  memcpy( keys[ 1 ], key_b, 32UL );
  FD_TEST( !fd_shdecfilter_has_required( f, &keys[ 0 ][ 0 ], 2UL ) );
  memcpy( keys[ 0 ], req, 32UL );
  FD_TEST( fd_shdecfilter_has_required( f, &keys[ 0 ][ 0 ], 2UL ) );
  FD_TEST( !fd_shdecfilter_has_required( f, NULL, 2UL ) );
  FD_TEST( !fd_shdecfilter_has_required( f, &keys[ 0 ][ 0 ], 0UL ) );

  /* 非法输入整批拒绝且不改动现有表。 */
  fd_shdecfilter_prog_ent_t bad[ 1UL ];
  memset( bad, 0, sizeof(bad) );
  memcpy( bad[ 0 ].key, key_a, 32UL );
  bad[ 0 ].pfx_cnt      = 1U;
  bad[ 0 ].pfx_len[ 0 ] = 9U;
  FD_TEST( fd_shdecfilter_set( f, 1UL, bad, 0UL, NULL )==-1 );
  bad[ 0 ].pfx_len[ 0 ] = 0U;
  bad[ 0 ].pfx_cnt      = 0U;
  FD_TEST( fd_shdecfilter_set( f, 1UL, bad, 0UL, NULL )==-1 );
  FD_TEST( fd_shdecfilter_set( f, FD_SHDECFILTER_PROG_ENTRY_MAX+1UL, ent, 0UL, NULL )==-1 );
  FD_TEST( fd_shdecfilter_set( f, 3UL, ent, FD_SHDECFILTER_REQ_MAX+1UL, req )==-1 );
  FD_TEST( fd_shdecfilter_set( f, 3UL, ent, 1UL, NULL )==-1 );
  FD_TEST( f->prog_cnt==3UL );

  /* 重复程序 id：首个出现的那组规则生效。 */
  fd_shdecfilter_prog_ent_t dup[ 2UL ];
  test_ent( &dup[ 0 ], key_a, 1U, pfx_a );
  test_ent( &dup[ 1 ], key_a, 2U, pfx_b );
  FD_TEST( !fd_shdecfilter_set( f, 2UL, dup, 0UL, NULL ) );
  FD_TEST( f->prog_cnt==1UL );
  FD_TEST( f->pfx_cnt ==1UL );
  FD_TEST( fd_shdecfilter_match( f, key_a, pfx_a, 1UL ) );

  /* 空请求清空整表。 */
  FD_TEST( !fd_shdecfilter_set( f, 0UL, NULL, 0UL, NULL ) );
  FD_TEST( f->prog_cnt==0UL );
  FD_TEST( f->pfx_cnt ==0UL );
  FD_TEST( f->req_cnt ==0UL );
  FD_TEST( !fd_shdecfilter_match( f, key_a, pfx_a, 4UL ) );
}

int
main( int     argc,
      char ** argv ) {
  fd_boot( &argc, &argv );

  char const * _page_sz = fd_env_strip_cmdline_cstr ( &argc, &argv, "--page-sz",  NULL, "gigantic"               );
  ulong        page_cnt = fd_env_strip_cmdline_ulong( &argc, &argv, "--page-cnt", NULL, 1UL                      );
  ulong        numa_idx = fd_env_strip_cmdline_ulong( &argc, &argv, "--numa-idx", NULL, fd_shmem_numa_idx( 0UL ) );

  fd_wksp_t * wksp = fd_wksp_new_anonymous( fd_cstr_to_shmem_page_sz( _page_sz ), page_cnt, fd_shmem_cpu_idx( numa_idx ), "wksp", 0UL );
  FD_TEST( wksp );

  void * mem = fd_wksp_alloc_laddr( wksp, fd_shdecfilter_align(), fd_shdecfilter_footprint(), 1UL );
  FD_TEST( mem );

  test_new_join( mem );
  test_set_match( mem );

  fd_wksp_free_laddr( mem );
  fd_wksp_delete_anonymous( wksp );

  FD_LOG_NOTICE(( "pass" ));
  fd_halt();
  return 0;
}
