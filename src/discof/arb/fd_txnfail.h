#ifndef HEADER_fd_src_discof_arb_fd_txnfail_h
#define HEADER_fd_src_discof_arb_fd_txnfail_h

#include <stddef.h>

#include "../../util/fd_util.h"

/* fd_txnfail_t 是失败交易通知环上的一条定长记录：只带付款人地址与所在 slot。
   execrp 在 txn_err != 0、顶层指令命中 shdecfilter、且账户表含 required
   program 时发布。环没有消费者，外部进程（bot failfeed）直接映射读取。 */

struct fd_txnfail {
  uchar payer[ 32UL ];
  ulong slot;
};
typedef struct fd_txnfail fd_txnfail_t;

FD_STATIC_ASSERT( sizeof(fd_txnfail_t)==40UL,                  txnfail_layout );
FD_STATIC_ASSERT( offsetof(fd_txnfail_t,payer)== 0UL,          txnfail_payer  );
FD_STATIC_ASSERT( offsetof(fd_txnfail_t,slot)==32UL,           txnfail_slot   );

#define FD_TXNFALL_LINK "txnfail"
#define FD_TXNFALL_DEPTH (4096UL)

#endif /* HEADER_fd_src_discof_arb_fd_txnfail_h */
