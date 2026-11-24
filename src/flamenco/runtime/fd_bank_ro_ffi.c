#include "fd_bank_ro_ffi.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* 上下文只持有 join 后的 banks 指针：bank 对象的工作区映射由调用方持有，本文件
   不接管它，也不复制 bank 池里的任何内容。 */

struct fd_bank_ro_ffi {
  fd_banks_t * banks;
};

fd_bank_ro_ffi_t *
fd_bank_ro_ffi_join( void * banks_obj ) {
  if( FD_UNLIKELY( !banks_obj ) ) return NULL;

  fd_banks_t * banks = fd_banks_join( banks_obj );
  if( FD_UNLIKELY( !banks ) ) return NULL;

  fd_bank_ro_ffi_t * ctx = malloc( sizeof( fd_bank_ro_ffi_t ) );
  if( FD_UNLIKELY( !ctx ) ) return NULL;

  ctx->banks = banks;
  return ctx;
}

int
fd_bank_ro_ffi_root( fd_bank_ro_ffi_t * ctx,
                     uchar *             out_blockhash,
                     ulong *             out_slot,
                     ulong *             out_block_height,
                     ushort *            out_accdb_fork_id ) {
  if( FD_UNLIKELY( !ctx ) ) return FD_BANK_RO_FFI_NO_ROOT;
  if( FD_UNLIKELY( !out_blockhash || !out_slot || !out_block_height || !out_accdb_fork_id ) )
    return FD_BANK_RO_FFI_NO_ROOT;

  /* 根 bank 每冻结一个块前移一次，一次读取只跨几条指令，撞上前移窗口的概率很低。
     连撞 8 次说明验证器在快速追块，交给调用方稍后重试，不在这里无限自旋。 */
  for( ulong i=0UL; i<8UL; i++ ) {
    ulong root_idx = FD_VOLATILE_CONST( ctx->banks->root_idx );
    if( FD_UNLIKELY( root_idx==ULONG_MAX ) ) return FD_BANK_RO_FFI_NO_ROOT;

    fd_bank_t * bank = fd_banks_root( ctx->banks );
    /* 根 bank 在两次读取之间被换下（或正在换下）：重来一次拿新的根。 */
    if( FD_UNLIKELY( !bank || bank->state!=FD_BANK_STATE_FROZEN ) ) continue;

    /* 根 bank 已冻结，它的 blockhash 队列不会再被写入；队列尾是最新一条，即根
       slot 自己的 blockhash。 */
    fd_blockhash_info_t const * last = fd_blockhashes_peek_last( &bank->f.block_hash_queue );
    if( FD_UNLIKELY( !last ) ) return FD_BANK_RO_FFI_EMPTY;

    /* 先取出全部字段，再确认根没有前移：两次 root_idx 一致时，槽位不可能被回收
       复用（只有前移才会释放旧根），这份快照因此可信。 */
    uchar  blockhash[ 32UL ];
    memcpy( blockhash, last->hash.uc, 32UL );
    ulong  slot         = bank->f.slot;
    ulong  block_height = bank->f.block_height;
    ushort fork_id      = bank->accdb_fork_id.val;

    if( FD_LIKELY( FD_VOLATILE_CONST( ctx->banks->root_idx )==root_idx ) ) {
      memcpy( out_blockhash, blockhash, 32UL );
      *out_slot          = slot;
      *out_block_height  = block_height;
      *out_accdb_fork_id = fork_id;
      return FD_BANK_RO_FFI_OK;
    }
  }

  return FD_BANK_RO_FFI_BUSY;
}

void
fd_bank_ro_ffi_leave( fd_bank_ro_ffi_t * ctx ) {
  free( ctx );
}
