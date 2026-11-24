#ifndef HEADER_fd_src_flamenco_runtime_fd_bank_ro_ffi_h
#define HEADER_fd_src_flamenco_runtime_fd_bank_ro_ffi_h

/* fd_bank_ro_ffi 是 `banks` 共享内存对象只读 join 的进程外 C ABI：给验证器之外的进程
   （Rust 侧的 `fd`）读根 bank 的 recent blockhash 用，把 `fd_banks_join`、
   `fd_banks_root` 与 `fd_blockhashes_peek_last` 包成几个只接受普通参数与指针的函数，
   调用方无需包含任何 firedancer 头文件。

   为什么需要这一层：`banks` 对象是「fd_banks_t 头 + bank 池 + 若干 CoW 结构」的复合
   布局，bank 池的元素偏移由构造时的 `max_live_slots`、`max_fork_width` 等参数算出；
   跨语言重复实现这份布局只会让两侧漂移。代价是本文件必须与 firedancer 用同一套编译参数
   构建，因此它放在 firedancer 的源码树里、由它自己的构建系统编译（见 `Local.mk`）。

   只读保证：join 与读取都不写映射内的任何字节（`fd_banks_join` 只在调用方地址空间里
   重算指针），因此调用方可以把工作区按只读方式映射进来。

   并发语义：读的是根 bank，它冻结之后其 blockhash 队列不再被写入；读取前后各取一次
   `banks->root_idx`，两次一致才认为这份快照可信（根 bank 前移时旧槽位可能被回收复用）。

   生命周期：join 成功返回上下文指针，之后所有读取都通过它；leave 释放上下文，
   工作区映射由调用方持有并负责解除。 */

#include "fd_bank.h"

FD_PROTOTYPES_BEGIN

struct fd_bank_ro_ffi;
typedef struct fd_bank_ro_ffi fd_bank_ro_ffi_t;

/* fd_bank_ro_ffi_root 的结果码。 */

#define FD_BANK_RO_FFI_OK      ( 0) /* 读到一份一致的快照 */
#define FD_BANK_RO_FFI_NO_ROOT (-1) /* banks 还没有根 bank（启动中），或根 bank 正在被换下 */
#define FD_BANK_RO_FFI_EMPTY   (-2) /* 根 bank 的 blockhash 队列为空（创世前后） */
#define FD_BANK_RO_FFI_BUSY    (-3) /* 读取期间根 bank 连续前移，调用方稍后重试 */

/* FD_BANK_RO_FFI_MAX_PROCESSING_AGE 是一条 blockhash 的有效期：用它组出来的交易在
   `block_height + 这个值` 之前有效（Agave 的 MAX_PROCESSING_AGE；`fd_rpc_tile.c` 的
   `getLatestBlockhash` 用同一个数）。外部消费端要的「last valid block height」就是
   `block_height` 加上它。 */

#define FD_BANK_RO_FFI_MAX_PROCESSING_AGE (150UL)

/* fd_bank_ro_ffi_join 建立只读 join。

     banks_obj  `banks` 对象在调用方地址空间中的首地址，只读映射即可，但不要求只读

   成功返回上下文指针；banks_obj 为空、magic 与版本不符或内存不足时返回 NULL（原因由
   fd 的日志给出）。 */

fd_bank_ro_ffi_t *
fd_bank_ro_ffi_join( void * banks_obj );

/* fd_bank_ro_ffi_root 读根 bank 的 recent blockhash 与该快照的坐标。

   out_blockhash 由调用方提供至少 32 字节；out_slot、out_block_height 与
   out_accdb_fork_id 分别给出根 bank 的 slot、block height 与它对应的账户库 fork id
   （与 `fd_accdb_ro_ffi_root_fork` 的返回值相同）。四个输出参数都非空，任一为空时按
   FD_BANK_RO_FFI_NO_ROOT 处理，不写任何输出。

   返回 FD_BANK_RO_FFI_OK 时四个输出都已写入；其余结果码不写输出。 */

int
fd_bank_ro_ffi_root( fd_bank_ro_ffi_t * ctx,
                     uchar *             out_blockhash,
                     ulong *             out_slot,
                     ulong *             out_block_height,
                     ushort *            out_accdb_fork_id );

/* fd_bank_ro_ffi_leave 释放上下文。ctx 可以为 NULL。 */

void
fd_bank_ro_ffi_leave( fd_bank_ro_ffi_t * ctx );

FD_PROTOTYPES_END

#endif /* HEADER_fd_src_flamenco_runtime_fd_bank_ro_ffi_h */
