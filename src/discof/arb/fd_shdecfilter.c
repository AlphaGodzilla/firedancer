#include "fd_shdecfilter.h"

#include <stddef.h>
#include <string.h>

FD_STATIC_ASSERT( (FD_SHDECFILTER_PROG_SLOT_MAX & (FD_SHDECFILTER_PROG_SLOT_MAX-1UL))==0UL, prog_slot_pow2 );
FD_STATIC_ASSERT( FD_SHDECFILTER_PROG_ENTRY_MAX>0UL,                                     prog_entry_nonzero );
FD_STATIC_ASSERT( FD_SHDECFILTER_PROG_ENTRY_MAX*2UL<=FD_SHDECFILTER_PROG_SLOT_MAX,        prog_load_factor );
FD_STATIC_ASSERT( FD_SHDECFILTER_PFX_MAX==FD_SHDECFILTER_PFX_PER_PROG_MAX*FD_SHDECFILTER_PROG_ENTRY_MAX, pfx_area_sz );
FD_STATIC_ASSERT( FD_SHDECFILTER_PFX_MAX<=65535UL,                                       pfx_off_ushort );
FD_STATIC_ASSERT( FD_SHDECFILTER_PFX_PER_PROG_MAX<=255UL,                               pfx_per_prog_fits_uchar );

FD_STATIC_ASSERT( sizeof(fd_shdecfilter_pfx_t )== 9UL,       pfx_layout        );
FD_STATIC_ASSERT( sizeof(fd_shdecfilter_prog_t)==36UL,       prog_layout       );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_prog_t,pfx_off)==32UL, prog_pfx_off );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_prog_t,pfx_cnt)==34UL, prog_pfx_cnt );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_prog_t,used)   ==35UL, prog_used    );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_pfx_t,pfx)     == 1UL, pfx_bytes    );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_shmem_t,prog)      ==    32UL, shmem_prog    );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_shmem_t,pfx_cnt)   ==  4640UL, shmem_pfx_cnt );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_shmem_t,pfx)       ==  4648UL, shmem_pfx     );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_shmem_t,req_cnt)   == 41512UL, shmem_req_cnt );
FD_STATIC_ASSERT( offsetof(fd_shdecfilter_shmem_t,req)       == 41520UL, shmem_req     );
FD_STATIC_ASSERT( sizeof(fd_shdecfilter_shmem_t)==41776UL,               shmem_layout  );

static inline ulong
shdecfilter_prog_insert( fd_shdecfilter_prog_t * prog,
                         ulong                   mask,
                         uchar const *           key ) {
  ulong idx = shdecfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( FD_LIKELY( !prog[ idx ].used ) ) return idx;
    if( FD_UNLIKELY( fd_memeq( prog[ idx ].key, key, 32UL ) ) ) return ULONG_MAX;
    idx = (idx+1UL) & mask;
  }
  return ULONG_MAX;
}

static inline ulong
shdecfilter_ver_load( fd_shdecfilter_shmem_t const * f ) {
  return __atomic_load_n( &f->version, __ATOMIC_ACQUIRE );
}

static inline ulong
shdecfilter_ver_begin( fd_shdecfilter_shmem_t * f ) {
  ulong ver = __atomic_load_n( &f->version, __ATOMIC_RELAXED );
  for(;;) {
    if( FD_UNLIKELY( ver & 1UL ) ) {
      FD_SPIN_PAUSE();
      ver = __atomic_load_n( &f->version, __ATOMIC_RELAXED );
      continue;
    }
    if( FD_LIKELY( __atomic_compare_exchange_n( &f->version, &ver, ver+1UL, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED ) ) ) return ver;
  }
}

static inline void
shdecfilter_ver_end( fd_shdecfilter_shmem_t * f,
                     ulong                    ver ) {
  __atomic_store_n( &f->version, ver+2UL, __ATOMIC_RELEASE );
}

ulong
fd_shdecfilter_align( void ) {
  return FD_SHDECFILTER_ALIGN;
}

ulong
fd_shdecfilter_footprint( void ) {
  ulong l = FD_LAYOUT_INIT;
  l = FD_LAYOUT_APPEND( l, FD_SHDECFILTER_ALIGN, sizeof(fd_shdecfilter_shmem_t) );
  return FD_LAYOUT_FINI( l, FD_SHDECFILTER_ALIGN );
}

void *
fd_shdecfilter_new( void * shmem ) {
  if( FD_UNLIKELY( !shmem ) ) {
    FD_LOG_WARNING(( "NULL shmem" ));
    return NULL;
  }
  if( FD_UNLIKELY( !fd_ulong_is_aligned( (ulong)shmem, FD_SHDECFILTER_ALIGN ) ) ) {
    FD_LOG_WARNING(( "misaligned shmem" ));
    return NULL;
  }

  memset( shmem, 0, fd_shdecfilter_footprint() );

  fd_shdecfilter_shmem_t * f = (fd_shdecfilter_shmem_t *)shmem;
  f->magic     = FD_SHDECFILTER_MAGIC;
  f->version   = 0UL;
  f->prog_mask = FD_SHDECFILTER_PROG_SLOT_MAX-1UL;
  f->prog_cnt  = 0UL;
  f->pfx_cnt   = 0UL;
  f->req_cnt   = 0UL;

  return shmem;
}

fd_shdecfilter_shmem_t *
fd_shdecfilter_join( void * shmem ) {
  if( FD_UNLIKELY( !shmem ) ) {
    FD_LOG_WARNING(( "NULL shmem" ));
    return NULL;
  }
  if( FD_UNLIKELY( !fd_ulong_is_aligned( (ulong)shmem, FD_SHDECFILTER_ALIGN ) ) ) {
    FD_LOG_WARNING(( "misaligned shmem" ));
    return NULL;
  }

  fd_shdecfilter_shmem_t * f = (fd_shdecfilter_shmem_t *)shmem;
  if( FD_UNLIKELY( f->magic!=FD_SHDECFILTER_MAGIC ) ) {
    FD_LOG_WARNING(( "bad magic" ));
    return NULL;
  }

  return f;
}

int
fd_shdecfilter_set( fd_shdecfilter_shmem_t *          f,
                    ulong                            cnt,
                    fd_shdecfilter_prog_ent_t const * ents,
                    ulong                            req_cnt,
                    uchar const *                    req ) {
  if( FD_UNLIKELY( cnt>FD_SHDECFILTER_PROG_ENTRY_MAX ) ) return -1;
  if( FD_UNLIKELY( req_cnt>FD_SHDECFILTER_REQ_MAX ) ) return -1;
  if( FD_UNLIKELY( req_cnt && !req ) ) return -1;

  ulong pfx_total = 0UL;
  for( ulong i=0UL; i<cnt; i++ ) {
    fd_shdecfilter_prog_ent_t const * ent = &ents[ i ];
    if( FD_UNLIKELY( !ent->pfx_cnt || (ulong)ent->pfx_cnt>FD_SHDECFILTER_PFX_PER_PROG_MAX ) ) return -1;
    for( ulong j=0UL; j<(ulong)ent->pfx_cnt; j++ ) {
      if( FD_UNLIKELY( (ulong)ent->pfx_len[ j ]>FD_SHDECFILTER_PFX_SZ_MAX ) ) return -1;
    }
    pfx_total += (ulong)ent->pfx_cnt;
  }
  if( FD_UNLIKELY( pfx_total>FD_SHDECFILTER_PFX_MAX ) ) return -1;

  ulong ver  = shdecfilter_ver_begin( f );
  ulong mask = f->prog_mask;

  f->prog_cnt = 0UL;
  f->pfx_cnt  = 0UL;
  f->req_cnt  = 0UL;
  memset( f->prog, 0, sizeof(f->prog) );
  memset( f->pfx,  0, sizeof(f->pfx) );
  memset( f->req,  0, sizeof(f->req) );

  ulong used     = 0UL;
  ulong pfx_used = 0UL;
  for( ulong i=0UL; i<cnt; i++ ) {
    fd_shdecfilter_prog_ent_t const * ent  = &ents[ i ];
    ulong                             slot = shdecfilter_prog_insert( f->prog, mask, ent->key );
    if( FD_UNLIKELY( slot==ULONG_MAX ) ) continue;

    fd_shdecfilter_prog_t * prog = &f->prog[ slot ];
    memcpy( prog->key, ent->key, 32UL );
    prog->pfx_off = (ushort)pfx_used;
    prog->pfx_cnt = ent->pfx_cnt;
    for( ulong j=0UL; j<(ulong)ent->pfx_cnt; j++ ) {
      fd_shdecfilter_pfx_t * pfx = &f->pfx[ pfx_used++ ];
      pfx->len = ent->pfx_len[ j ];
      memcpy( pfx->pfx, ent->pfx_data[ j ], FD_SHDECFILTER_PFX_SZ_MAX );
    }
    prog->used = 1;
    used++;
  }

  for( ulong i=0UL; i<req_cnt; i++ ) {
    memcpy( f->req[ i ], req + 32UL*i, 32UL );
  }

  f->pfx_cnt  = pfx_used;
  f->prog_cnt = used;
  f->req_cnt  = req_cnt;
  shdecfilter_ver_end( f, ver );
  return 0;
}
