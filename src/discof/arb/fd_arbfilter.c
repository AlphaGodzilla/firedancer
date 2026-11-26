#include "fd_arbfilter.h"

#include <stddef.h>
#include <string.h>

/* 槽数与条目上限的分工见头文件：槽数固定且是 2 的幂，条目上限不超过
   槽数的一半，装载率因此永远 <= 0.5，未命中查询的探测次数保持个位数。 */

FD_STATIC_ASSERT( (FD_ARBFILTER_PROG_SLOT_MAX & (FD_ARBFILTER_PROG_SLOT_MAX-1UL))==0UL, prog_slot_pow2   );
FD_STATIC_ASSERT( (FD_ARBFILTER_ACCT_SLOT_MAX & (FD_ARBFILTER_ACCT_SLOT_MAX-1UL))==0UL, acct_slot_pow2   );
FD_STATIC_ASSERT( FD_ARBFILTER_PROG_ENTRY_MAX>0UL,                                      prog_entry_nonzero );

/* 装载率上限：任何一张表装满可配置条目时，槽数仍有一半是空的。这是热路径
   上「未命中查询代价有界」的唯一依据，不能放宽。 */
FD_STATIC_ASSERT( FD_ARBFILTER_PROG_ENTRY_MAX*2UL<=FD_ARBFILTER_PROG_SLOT_MAX, prog_load_factor );
FD_STATIC_ASSERT( FD_ARBFILTER_ACCT_ENTRY_MAX*2UL<=FD_ARBFILTER_ACCT_SLOT_MAX, acct_load_factor );

/* 前缀区的容量按「程序条目铺满每程序上限」算，因此合法的 prog_set 请求
   一定能装下；前缀坐标用 ushort 存，容量必须落在 ushort 之内。 */
FD_STATIC_ASSERT( FD_ARBFILTER_PFX_MAX==FD_ARBFILTER_PFX_PER_PROG_MAX*FD_ARBFILTER_PROG_ENTRY_MAX, pfx_area_sz );
FD_STATIC_ASSERT( FD_ARBFILTER_PFX_MAX<=65535UL,                                                  pfx_off_ushort );
/* 单程序上限存在 fd_arbfilter_prog_t.pfx_cnt（uchar）里，超过 255 条就装不下：
   这一条把「配置侧上限」和「表项字段宽度」钉在一起，改大前者而忘记加宽字段时
   构建失败，而不是静默截断成低 8 位。 */
FD_STATIC_ASSERT( FD_ARBFILTER_PFX_PER_PROG_MAX<=255UL, pfx_per_prog_fits_uchar );

/* 表项与对象的字节布局是跨进程 ABI：fd crate（Rust）逐位镜像同一份布局，
   任何一处改动都必须同步两边并把 FD_ARBFILTER_MAGIC 的版本号加一。 */
FD_STATIC_ASSERT( sizeof(fd_arbfilter_pfx_t )==24UL, pfx_layout  );
FD_STATIC_ASSERT( sizeof(fd_arbfilter_ent_t )==33UL, ent_layout  );
FD_STATIC_ASSERT( sizeof(fd_arbfilter_prog_t)==36UL, prog_layout );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_prog_t,pfx_off)==32UL, prog_pfx_off );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,prog    )==    32UL, shmem_prog      );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,pfx_cnt )==  4640UL, shmem_pfx_cnt   );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,pfx     )==  4648UL, shmem_pfx       );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,acct_mask)== 102952UL, shmem_acct_mask );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,acct    )== 102968UL, shmem_acct      );
FD_STATIC_ASSERT( offsetof(fd_arbfilter_shmem_t,stat_prog)==170552UL, shmem_stat_prog );
FD_STATIC_ASSERT( sizeof(fd_arbfilter_shmem_t)==170632UL,             shmem_layout    );

/* arbfilter_acct_insert 把 key 放进热账户表，重复的 key 只存一份。返回 1 表示
   占用了新槽，0 表示 key 已经在表里。槽数不小于待插入 key 上限时循环一定能
   找到空槽，因此不会丢 key。 */

static inline int
arbfilter_acct_insert( fd_arbfilter_ent_t * ent,
                       ulong                mask,
                       uchar const *        key ) {
  ulong idx = arbfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( FD_LIKELY( !ent[ idx ].used ) ) {
      memcpy( ent[ idx ].key, key, 32UL );
      ent[ idx ].used = 1;
      return 1;
    }
    if( FD_UNLIKELY( fd_memeq( ent[ idx ].key, key, 32UL ) ) ) return 0; /* 重复 key */
    idx = (idx+1UL) & mask;
  }
  return 0;
}

/* arbfilter_prog_insert 在程序表里为 key 找一个空槽，返回槽号；key 已经在
   表里时返回 ULONG_MAX（调用方按「重复的程序 id 只存一份、首个出现的那组
   前缀生效」处理）。 */

static inline ulong
arbfilter_prog_insert( fd_arbfilter_prog_t * prog,
                       ulong                 mask,
                       uchar const *         key ) {
  ulong idx = arbfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( FD_LIKELY( !prog[ idx ].used ) ) return idx;
    if( FD_UNLIKELY( fd_memeq( prog[ idx ].key, key, 32UL ) ) ) return ULONG_MAX;
    idx = (idx+1UL) & mask;
  }
  return ULONG_MAX;
}

/* arbfilter_ver_load 读取配置表的 seqlock 序号。奇数表示某个写方正在替换
   配置表。 */

static inline ulong
arbfilter_ver_load( fd_arbfilter_shmem_t const * f ) {
  return __atomic_load_n( &f->version, __ATOMIC_ACQUIRE );
}

/* arbfilter_ver_begin 抢占写权限：把序号从偶数 CAS 成该偶数+1。

   CAS 是写方之间的互斥手段：序号为奇数时说明另一个写方正在改表，后来者
   自旋等待它结束，不会有两张表交错写入，也不会出现两个写方各自把序号
   从同一个偶数推进一格、让读方误以为表已稳定的情况。抢占成功返回原来的
   偶数序号，arbfilter_ver_end 用它算出新的稳定序号。

   写方在持有写权限期间崩溃会让序号永久停在奇数：之后的写方会一直自旋，
   读方则按未命中返回直到验证器重启。这条路径只影响本地配置工具，代价是
   可接受的。 */

static inline ulong
arbfilter_ver_begin( fd_arbfilter_shmem_t * f ) {
  ulong ver = __atomic_load_n( &f->version, __ATOMIC_RELAXED );
  for(;;) {
    if( FD_UNLIKELY( ver & 1UL ) ) { /* 另一个写方正在替换 */
      FD_SPIN_PAUSE();
      ver = __atomic_load_n( &f->version, __ATOMIC_RELAXED );
      continue;
    }
    /* 弱 CAS 允许伪失败；失败时 ver 已被更新成当前值，回到循环顶部重新
       判断奇偶。 */
    if( FD_LIKELY( __atomic_compare_exchange_n( &f->version, &ver, ver+1UL, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED ) ) ) return ver;
  }
}

/* arbfilter_ver_end 结束写入：把序号推进到下一个偶数。写方独占奇数序号，
   因此这一次 store 不会与任何其它写方冲突。 */

static inline void
arbfilter_ver_end( fd_arbfilter_shmem_t * f,
                   ulong                  ver ) {
  __atomic_store_n( &f->version, ver+2UL, __ATOMIC_RELEASE ); /* 偶数：稳定 */
}

ulong
fd_arbfilter_align( void ) {
  return FD_ARBFILTER_ALIGN;
}

ulong
fd_arbfilter_footprint( void ) {
  ulong l = FD_LAYOUT_INIT;
  l = FD_LAYOUT_APPEND( l, FD_ARBFILTER_ALIGN, sizeof(fd_arbfilter_shmem_t) );
  return FD_LAYOUT_FINI( l, FD_ARBFILTER_ALIGN );
}

void *
fd_arbfilter_new( void * shmem ) {
  if( FD_UNLIKELY( !shmem ) ) {
    FD_LOG_WARNING(( "NULL shmem" ));
    return NULL;
  }
  if( FD_UNLIKELY( !fd_ulong_is_aligned( (ulong)shmem, FD_ARBFILTER_ALIGN ) ) ) {
    FD_LOG_WARNING(( "misaligned shmem" ));
    return NULL;
  }

  memset( shmem, 0, fd_arbfilter_footprint() );

  fd_arbfilter_shmem_t * f = (fd_arbfilter_shmem_t *)shmem;
  f->magic     = FD_ARBFILTER_MAGIC;
  f->version   = 0UL;
  f->prog_mask = FD_ARBFILTER_PROG_SLOT_MAX-1UL;
  f->prog_cnt  = 0UL;
  f->pfx_cnt   = 0UL;
  f->acct_mask = FD_ARBFILTER_ACCT_SLOT_MAX-1UL;
  f->acct_cnt  = 0UL;

  return shmem;
}

fd_arbfilter_shmem_t *
fd_arbfilter_join( void * shmem ) {
  if( FD_UNLIKELY( !shmem ) ) {
    FD_LOG_WARNING(( "NULL shmem" ));
    return NULL;
  }
  if( FD_UNLIKELY( !fd_ulong_is_aligned( (ulong)shmem, FD_ARBFILTER_ALIGN ) ) ) {
    FD_LOG_WARNING(( "misaligned shmem" ));
    return NULL;
  }

  fd_arbfilter_shmem_t * f = (fd_arbfilter_shmem_t *)shmem;
  if( FD_UNLIKELY( f->magic!=FD_ARBFILTER_MAGIC ) ) {
    FD_LOG_WARNING(( "bad magic" ));
    return NULL;
  }

  return f;
}

int
fd_arbfilter_prog_set( fd_arbfilter_shmem_t *          f,
                       ulong                          cnt,
                       fd_arbfilter_prog_ent_t const * ents ) {
  if( FD_UNLIKELY( cnt>FD_ARBFILTER_PROG_ENTRY_MAX ) ) return -1;

  /* 越界检查全部在写入前完成：任何一个条目非法都让整次请求失败，运行中的
     表保持原样，不会留下半套配置。 */
  ulong pfx_total = 0UL;
  for( ulong i=0UL; i<cnt; i++ ) {
    fd_arbfilter_prog_ent_t const * ent = &ents[ i ];
    if( FD_UNLIKELY( (ulong)ent->pfx_cnt>FD_ARBFILTER_PFX_PER_PROG_MAX ) ) return -1;
    if( FD_UNLIKELY( !ent->pfx_cnt ) ) return -1; /* 每条规则都必须有前缀与位图 */
    for( ulong j=0UL; j<(ulong)ent->pfx_cnt; j++ ) {
      ulong len = (ulong)ent->pfx_len[ j ];
      if( FD_UNLIKELY( !len || len>FD_ARBFILTER_PFX_SZ_MAX ) ) return -1;
    }
    pfx_total += (ulong)ent->pfx_cnt;
  }
  if( FD_UNLIKELY( pfx_total>FD_ARBFILTER_PFX_MAX ) ) return -1;

  ulong ver  = arbfilter_ver_begin( f );
  ulong mask = f->prog_mask;

  /* 先把两个计数置 0 再清表：即使读方读到替换中的内容，也不会看到超出
     计数的条目。 */
  f->prog_cnt = 0UL;
  f->pfx_cnt  = 0UL;
  memset( f->prog, 0, sizeof(f->prog) );
  memset( f->pfx,  0, sizeof(f->pfx) );

  ulong used     = 0UL;
  ulong pfx_used = 0UL;
  for( ulong i=0UL; i<cnt; i++ ) {
    fd_arbfilter_prog_ent_t const * ent  = &ents[ i ];
    ulong                           slot = arbfilter_prog_insert( f->prog, mask, ent->key );
    if( FD_UNLIKELY( slot==ULONG_MAX ) ) continue; /* 重复的程序 id：首个生效 */

    fd_arbfilter_prog_t * prog = &f->prog[ slot ];
    memcpy( prog->key, ent->key, 32UL );
    prog->pfx_off = (ushort)pfx_used;
    prog->pfx_cnt = ent->pfx_cnt;
    for( ulong j=0UL; j<(ulong)ent->pfx_cnt; j++ ) {
      fd_arbfilter_pfx_t * pfx = &f->pfx[ pfx_used++ ];
      pfx->len    = ent->pfx_len[ j ];
      pfx->bitmap = ent->pfx_bitmap[ j ];
      memcpy( pfx->pfx, ent->pfx_data[ j ], FD_ARBFILTER_PFX_SZ_MAX );
    }
    prog->used = 1;
    used++;
  }

  f->pfx_cnt  = pfx_used;
  f->prog_cnt = used;
  arbfilter_ver_end( f, ver );
  return 0;
}

int
fd_arbfilter_acct_set( fd_arbfilter_shmem_t * f,
                       ulong                  cnt,
                       uchar const            (*keys)[ 32UL ] ) {
  if( FD_UNLIKELY( cnt>FD_ARBFILTER_ACCT_ENTRY_MAX ) ) return -1;

  ulong ver  = arbfilter_ver_begin( f );
  ulong mask = f->acct_mask;

  f->acct_cnt = 0UL;
  memset( f->acct, 0, sizeof(f->acct) );

  ulong used = 0UL;
  for( ulong i=0UL; i<cnt; i++ )
    used += (ulong)arbfilter_acct_insert( f->acct, mask, keys[ i ] );

  f->acct_cnt = used;
  arbfilter_ver_end( f, ver );
  return 0;
}

ulong
fd_arbfilter_prog_idx( fd_arbfilter_shmem_t const * f,
                       uchar const *                key ) {
  ulong mask = f->prog_mask; /* 格式化后不再改变 */

  for( ulong retry=0UL; retry<FD_ARBFILTER_SEQ_RETRY; retry++ ) {
    ulong ver = arbfilter_ver_load( f );
    if( FD_UNLIKELY( ver & 1UL ) ) { /* 写方正在替换 */
      FD_SPIN_PAUSE();
      continue;
    }

    ulong res = arbfilter_prog_find( f->prog, mask, key );

    if( FD_LIKELY( arbfilter_ver_load( f )==ver ) ) return res;
  }
  return ULONG_MAX;
}

ulong
fd_arbfilter_acct_idx( fd_arbfilter_shmem_t const * f,
                       uchar const *                key ) {
  ulong mask = f->acct_mask; /* 格式化后不再改变 */

  for( ulong retry=0UL; retry<FD_ARBFILTER_SEQ_RETRY; retry++ ) {
    ulong ver = arbfilter_ver_load( f );
    if( FD_UNLIKELY( ver & 1UL ) ) { /* 写方正在替换 */
      FD_SPIN_PAUSE();
      continue;
    }

    ulong res = arbfilter_acct_find( f->acct, mask, key, NULL );

    if( FD_LIKELY( arbfilter_ver_load( f )==ver ) ) return res;
  }
  return ULONG_MAX;
}
