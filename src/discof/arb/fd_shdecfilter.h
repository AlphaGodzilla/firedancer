#ifndef HEADER_fd_src_discof_arb_fd_shdecfilter_h
#define HEADER_fd_src_discof_arb_fd_shdecfilter_h

#include "../../ballet/txn/fd_txn.h"

/* fd_shdecfilter 是 execrp 失败交易筛选用的共享内存对象。它只回答两个问题：

     1. 这条顶层指令的程序与指令数据是否属于 shdec 支持的指令（程序 -> 前缀）；
     2. 这笔交易的账户表里有没有配置的 required program（pump_amm / DLMM）。

   arbfilter 在每条指令执行成功时判定，且规则带池与两个 mint 的位号；本对象不参与
   执行期的命中累积，只在交易失败结束之后由 execrp 扫顶层指令时只读访问。规则前缀
   允许长度为 0：shdec 里没有稳定首部判据的 decoder 用程序级规则兜底，只要顶层指令
   的程序是它就算命中。

   对象布局是跨进程 ABI：fd crate 的 layout 镜像逐字段一致，任何布局改动必须同时改
   两侧并递增 FD_SHDECFILTER_MAGIC 的版本号。 */

#define FD_SHDECFILTER_MAGIC (0x5348444543464C31UL) /* "SHDECFL1" */
#define FD_SHDECFILTER_ALIGN (128UL)

/* 程序表槽数 / 可配置程序条目数：与 arbfilter 相同的 0.5 装载率上限，读方未命中
   探测有界。 */
#define FD_SHDECFILTER_PROG_SLOT_MAX  (128UL)
#define FD_SHDECFILTER_PROG_ENTRY_MAX (64UL)

/* 前缀最长 8 字节；单程序最多 64 条规则；规则区容量按两上限相乘固定，
   任何合法请求都装得下。 */
#define FD_SHDECFILTER_PFX_SZ_MAX       (8UL)
#define FD_SHDECFILTER_PFX_PER_PROG_MAX (64UL)
#define FD_SHDECFILTER_PFX_MAX (FD_SHDECFILTER_PFX_PER_PROG_MAX*FD_SHDECFILTER_PROG_ENTRY_MAX)

/* required program 的条目上限：当前只需要 pump_amm 与 DLMM 两个。 */
#define FD_SHDECFILTER_REQ_MAX (8UL)

/* 读方撞上并发替换时的重试上限，用尽按未命中处理。 */
#define FD_SHDECFILTER_SEQ_RETRY (8UL)

/* 一条规则：len 可为 0..=8。len==0 表示只按程序 id 匹配；否则比较 data 前 len
   字节。 */
struct fd_shdecfilter_pfx {
  uchar len;
  uchar pfx[ FD_SHDECFILTER_PFX_SZ_MAX ];
};
typedef struct fd_shdecfilter_pfx fd_shdecfilter_pfx_t;

/* 程序表的一个槽：32 字节程序 id、规则区起点与条数。 */
struct fd_shdecfilter_prog {
  uchar  key[ 32UL ];
  ushort pfx_off;
  uchar  pfx_cnt;
  uchar  used;
};
typedef struct fd_shdecfilter_prog fd_shdecfilter_prog_t;

/* fd_shdecfilter_set 的输入项：一个程序与它的一组规则前缀。 */
typedef struct {
  uchar key[ 32UL ];
  uchar pfx_cnt;
  uchar pfx_len [ FD_SHDECFILTER_PFX_PER_PROG_MAX ];
  uchar pfx_data[ FD_SHDECFILTER_PFX_PER_PROG_MAX ][ FD_SHDECFILTER_PFX_SZ_MAX ];
} fd_shdecfilter_prog_ent_t;

struct fd_shdecfilter_shmem {
  ulong magic;
  ulong version;   /* seqlock：偶数稳定，奇数写入中 */
  ulong prog_mask; /* 恒为 FD_SHDECFILTER_PROG_SLOT_MAX-1 */
  ulong prog_cnt;

  fd_shdecfilter_prog_t prog[ FD_SHDECFILTER_PROG_SLOT_MAX ];

  ulong pfx_cnt;
  fd_shdecfilter_pfx_t pfx[ FD_SHDECFILTER_PFX_MAX ];

  ulong req_cnt; /* required program 条数，0..=FD_SHDECFILTER_REQ_MAX */
  uchar req[ FD_SHDECFILTER_REQ_MAX ][ 32UL ];
};
typedef struct fd_shdecfilter_shmem fd_shdecfilter_shmem_t;

/* 与 arbfilter_hash / crates/fd 的 arbfilter_hash 逐位一致。 */
FD_FN_PURE static inline ulong
shdecfilter_hash( uchar const * key ) {
  ulong h = 0xcbf29ce484222325UL;
  for( ulong i=0UL; i<4UL; i++ ) {
    h ^= FD_LOAD( ulong, key + 8UL*i );
    h *= 0x100000001b3UL;
  }
  return h;
}

static inline ulong
shdecfilter_prog_find( fd_shdecfilter_prog_t const * ent,
                       ulong                          mask,
                       uchar const *                  key ) {
  ulong idx = shdecfilter_hash( key ) & mask;
  for( ulong probe=0UL; probe<=mask; probe++ ) {
    if( !ent[ idx ].used ) break;
    if( FD_UNLIKELY( fd_memeq( ent[ idx ].key, key, 32UL ) ) ) return idx;
    idx = (idx+1UL) & mask;
  }
  return ULONG_MAX;
}

/* 判定一条顶层指令是否命中 shdecfilter。返回 1 命中、0 未命中。 */
static inline int
fd_shdecfilter_match( fd_shdecfilter_shmem_t const * f,
                      uchar const *                  program_id,
                      uchar const *                  data,
                      ulong                          data_len ) {
  ulong mask = f->prog_mask;

  for( ulong retry=0UL; retry<FD_SHDECFILTER_SEQ_RETRY; retry++ ) {
    ulong ver = __atomic_load_n( &f->version, __ATOMIC_ACQUIRE );
    if( FD_UNLIKELY( ver & 1UL ) ) {
      FD_SPIN_PAUSE();
      continue;
    }

    int hit = 0;
    ulong slot = shdecfilter_prog_find( f->prog, mask, program_id );
    if( FD_LIKELY( slot!=ULONG_MAX ) ) {
      fd_shdecfilter_prog_t const * ent = &f->prog[ slot ];
      ulong off = (ulong)ent->pfx_off;
      ulong cnt = (ulong)ent->pfx_cnt;
      if( FD_LIKELY( off+cnt<=FD_SHDECFILTER_PFX_MAX ) ) {
        for( ulong i=0UL; i<cnt; i++ ) {
          fd_shdecfilter_pfx_t const * pfx = &f->pfx[ off+i ];
          ulong len = (ulong)pfx->len;
          if( len==0UL ) { hit = 1; break; }
          if( FD_UNLIKELY( len>data_len || len>FD_SHDECFILTER_PFX_SZ_MAX ) ) continue;
          if( fd_memeq( pfx->pfx, data, len ) ) { hit = 1; break; }
        }
      }
    }

    if( FD_LIKELY( __atomic_load_n( &f->version, __ATOMIC_ACQUIRE )==ver ) ) return hit;
  }
  return 0;
}

/* 在 keys[0..key_cnt)（每项 32 字节）里查有没有 required program。 */
static inline int
fd_shdecfilter_has_required( fd_shdecfilter_shmem_t const * f,
                             uchar const *                  keys,
                             ulong                          key_cnt ) {
  if( FD_UNLIKELY( !keys || !key_cnt ) ) return 0;

  for( ulong retry=0UL; retry<FD_SHDECFILTER_SEQ_RETRY; retry++ ) {
    ulong ver = __atomic_load_n( &f->version, __ATOMIC_ACQUIRE );
    if( FD_UNLIKELY( ver & 1UL ) ) {
      FD_SPIN_PAUSE();
      continue;
    }

    int found = 0;
    ulong req_cnt = f->req_cnt;
    if( FD_UNLIKELY( req_cnt>FD_SHDECFILTER_REQ_MAX ) ) req_cnt = FD_SHDECFILTER_REQ_MAX;
    for( ulong i=0UL; i<req_cnt && !found; i++ ) {
      uchar const * req = f->req[ i ];
      for( ulong j=0UL; j<key_cnt; j++ ) {
        if( FD_UNLIKELY( fd_memeq( req, keys + 32UL*j, 32UL ) ) ) {
          found = 1;
          break;
        }
      }
    }

    if( FD_LIKELY( __atomic_load_n( &f->version, __ATOMIC_ACQUIRE )==ver ) ) return found;
  }
  return 0;
}

FD_PROTOTYPES_BEGIN

FD_FN_CONST ulong
fd_shdecfilter_align( void );

FD_FN_CONST ulong
fd_shdecfilter_footprint( void );

void *
fd_shdecfilter_new( void * shmem );

fd_shdecfilter_shmem_t *
fd_shdecfilter_join( void * shmem );

/* 整表替换程序表、规则区与 required program 列表。任何非法条目让整次请求失败且
   不改动现有表。 */
int
fd_shdecfilter_set( fd_shdecfilter_shmem_t *          f,
                    ulong                            cnt,
                    fd_shdecfilter_prog_ent_t const * ents,
                    ulong                            req_cnt,
                    uchar const *                    req );

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_discof_arb_fd_shdecfilter_h */
