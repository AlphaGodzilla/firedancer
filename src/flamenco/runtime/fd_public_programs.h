#ifndef HEADER_fd_src_flamenco_runtime_fd_public_programs_h
#define HEADER_fd_src_flamenco_runtime_fd_public_programs_h

/* 官方公共程序（Solana / SPL 团队维护，人人都在用）：token program、
   token-2022、associated token account、memo v1/v3。

   这些程序不是套利对象：它们的指令判别符是固定的、与任何池子状态无关，一笔
   交易里它们出现得又极其频繁（每笔 swap 都有几次 token 转账、可能还有建
   ATA 与 memo）。arbfilter 因此只在配置侧拒绝给它们装规则（`fdctl arb`），
   运行期不为它们做任何判定——一笔交易里它们的指令只是程序表探测未命中。

   这份表是「公共程序」的唯一出处：配置侧（`fdctl arb`）用它拒掉不该装的规则，
   避免两边各写一份。 */

#include "../fd_flamenco_base.h"

FD_PROTOTYPES_BEGIN

/* TokenkegQfeZyiNwAJbNbGKPFXCWuBvf9Ss623VQ5DA */
extern const fd_pubkey_t fd_public_token_program_id;
/* TokenzQdBNbLqP5VEhdkAS6EPFLC1PHnBqCXEpPxuEb */
extern const fd_pubkey_t fd_public_token_2022_program_id;
/* ATokenGPvbdGVxr1b2hvZbsiqW5xWH25efTNsLJA8knL */
extern const fd_pubkey_t fd_public_associated_token_program_id;
/* MemoSq4gqABAXKb96qnH8TysNcWxMyWCqXgDLGmfcHr */
extern const fd_pubkey_t fd_public_memo_v3_program_id;
/* Memo1UhkJRfHyvLMcVucJwxXeuD728EqVDDwQDxFMNo（已废弃，仍留在主网） */
extern const fd_pubkey_t fd_public_memo_v1_program_id;

/* 上面五个组成的数组，便于线性遍历。 */
#define FD_PUBLIC_PROGRAM_CNT (5UL)
extern const fd_pubkey_t fd_public_program_ids[ FD_PUBLIC_PROGRAM_CNT ];

/* 执行表之外的原生程序，见下方 fd_pubkey_is_native_runtime_program。 */
#define FD_NATIVE_RUNTIME_PROGRAM_CNT (7UL)

/* fd_pubkey_is_public_program 判断 key 是否属于上表（官方公共程序）。
   线性比较 5 个 32 字节 key：全部落在同一两条缓存行里，最坏 160 B 比较，
   比一次哈希划算。 */

FD_FN_PURE static inline int
fd_pubkey_is_public_program( fd_pubkey_t const * key ) {
  for( ulong i=0UL; i<FD_PUBLIC_PROGRAM_CNT; i++ )
    if( FD_UNLIKELY( fd_memeq( fd_public_program_ids[ i ].uc, key->uc, 32UL ) ) ) return 1;
  return 0;
}

/* fd_pubkey_is_native_runtime_program 判断 key 是否是「执行表之外的原生
   程序」：stake、stake config、config、feature、address lookup table、
   sysvar 与 native loader。它们的执行分派不经过
   fd_native_program_fn_lookup_tbl（各自有专用代码路径），
   fd_executor_pubkey_is_native_builtin 因此认不出它们。配置侧没有账户
   owner 可查，只能用这张 id 表补齐，否则配出一条静默永不命中的规则。 */

extern const fd_pubkey_t fd_native_runtime_program_ids[ FD_NATIVE_RUNTIME_PROGRAM_CNT ];

static inline int
fd_pubkey_is_native_runtime_program( fd_pubkey_t const * key ) {
  for( ulong i=0UL; i<FD_NATIVE_RUNTIME_PROGRAM_CNT; i++ )
    if( FD_UNLIKELY( fd_memeq( fd_native_runtime_program_ids[ i ].uc, key->uc, 32UL ) ) ) return 1;
  return 0;
}

/* 配置侧把「不可能是套利对象」的程序拒掉，判据四份：执行表里的原生 builtin
   （fd_executor_pubkey_is_native_builtin）、执行表之外的原生程序
   （fd_pubkey_is_native_runtime_program）、precompile
   （fd_executor_lookup_native_precompile_program），再加上本表的公共程序
   （fd_pubkey_is_public_program）。运行期不做这个判定——这些程序的指令只是
   程序表探测未命中；加第五类时配置侧与 `fdctl arb` 同批改。 */

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_flamenco_runtime_fd_public_programs_h */
