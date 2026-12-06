#ifndef HEADER_fd_src_discof_replay_fd_replay_tile_h
#define HEADER_fd_src_discof_replay_fd_replay_tile_h

/* Banks and Reasm
   =================

   OVERVIEW

   Reasm maintains a tree of FEC sets organized as a main tree (rooted
   at the published root) plus orphan trees.  Each FEC set in the
   connected tree may be associated with a bank via bank_idx, or be
   still unreplayed.  In general, reasm tries to approximate the state
   of banks as closely as possible.  It's inexact, because reasm is
   stored at the FEC unit, while banks are stored at the slot unit.

   When reasm delivers a FEC set (via fd_reasm_pop), the replay tile
   processes it by assigning it a bank.  If it's the first FEC in a
   slot (fec_set_idx==0), a new bank is provisioned from the parent's
   bank.  Subsequent FECs in the same slot inherit the bank_idx from
   the preceding FEC.  This means all FEC sets within a single slot
   share the same bank_idx, with the exception of equivocating FECs.

   PUBLISHING (ROOT ADVANCEMENT)

   When a new consensus root is finalized, replay advances the
   published root along the rooted fork as far as possible.  A block
   on the rooted fork is safe to prune when it and all minority fork
   subtrees branching from it have refcnt 0.  Publishing calls
   fd_store_publish to prune the store of any FEC sets below the new
   root.

   REASM EVICTION (POOL-PRESSURE EVICTION)

   When the reasm pool is nearly full (1 free element remaining) and a
   new FEC needs to be inserted, reasm runs its eviction policy to free
   space.  The eviction in general prioritizes orphans first, and then
   frontier slots that are incomplete.

   If eviction succeeds, the evicted chain is returned as a linked
   list of pool elements (removed from maps but still acquired in
   the pool).  The replay tile is responsible for:
     1. Publishing each evicted FEC to repair (REPLAY_SIG_REASM_EVICTED)
        so repair can re-request the data.
     2. Releasing each evicted element back to the reasm pool before
        the next insert.

   It's important to note that replay bank eviction is NOT coupled with
   reasm FEC eviction.  Reasm FEC eviction is triggered by the reasm pool
   being full, and is independent of the replay bank eviction.  Reasm
   FEC eviction is triggered by the reasm pool being full while banks
   eviction is triggered by the banks being full and the scheduler
   being drained.

   By evicting and publishing evicted FECs to repair, replay is
   attempting a "go-around" strategy to ensure progress is made even
   when memory pressure is high.  An evicted FEC - if valid - will be
   requested by repair and eventually re-delivered to replay, where
   hopefully by then there will be pool capacity to insert and replay
   the FEC.

   SNAPSHOT PRODUCTION

   Snapshot production is either periodically scheduled (driven by
   replay tile) or externally requested (through admin tile).  The
   replay tile stops compaction (via snapshot_sync) and rooting until
   the snapshot is created.

   ALPENGLOW

   Under alpenglow, the replay tile doesn't use the reasm, but rather
   relies on rotor to deliver FECs. Similar to reasm, rotor delivers
   FECs in replayable order, with no restrictions on interleaving
   between forks. Every delivered FEC is already in store. Alpenglow
   also introduces the double merkle root, which uniquely identifies
   each FEC set as part of one slot version. For equivocating slots, the
   block_id is known before delivery, and so replay can identify how to
   allocate banks in the equivocation case.

   Replay can rely on the fact that any new version of the slot
   (equivocations or not) is delivered from FEC 0 — blocks are never
   delivered starting mid-block. There is also at most one live delivery
   stream per logical block.  When the turbine version is being streamed
   in, the block_id is still unknown, but if a votor-driven version of
   the block arrives before the turbine copy is complete, the turbine
   copy is abandoned, and will never finish delivering to replay.

   Alpenglow simplifies eviction logic by removing the notion of reasm
   evictions.  Rotor is sized to protocol limits and will not have
   evictions; and thus can be relied on to always have all data since
   the root. Banks can still evict.  On an eviction, some context in the
   replayable chain of FECs is lost, and newer incoming FECs may be
   unlinked.  When this happens, replay sends a signal to rotor to send
   the next FEC with the full replayable path from root. Replay will
   need to drain the rotor dcache until it receives a FEC that is
   connected, and then resume normal replay.  It may need to drop FECs
   that have already been replayed, or send multiple signals to rotor to
   re-deliver. */

#include "../poh/fd_poh_tile.h"
#include "../../disco/tiles.h"
#include "../../choreo/votor/ag_cert.h"
#include "../../flamenco/alpenglow/fd_block_marker.h"
#include "fd_sched.h"

#define REPLAY_SIG_SLOT_COMPLETED (0)
#define REPLAY_SIG_SLOT_DEAD      (1)
#define REPLAY_SIG_ROOT_ADVANCED  (2)
#define REPLAY_SIG_RESET          (3)
#define REPLAY_SIG_BECAME_LEADER  (4)
#define REPLAY_SIG_OC_ADVANCED    (5)
#define REPLAY_SIG_TXN_EXECUTED   (6)
#define REPLAY_SIG_REASM_EVICTED  (7)
#define REPLAY_SIG_WFS_DONE       (8)
#define REPLAY_SIG_DROP_BANK_REF  (9)
#define REPLAY_SIG_SNAP_START     (10)
#define REPLAY_SIG_FINAL_CERT     (11)
#define REPLAY_SIG_LEADER_FOOTER  (12)
#define REPLAY_SIG_MISSING_FEC    (13)
#define REPLAY_SIG_NEXT_LEADER    (14)
#define REPLAY_SIG_SLOT_STATES    (15)

/* replay_out mcache seq[i] slots */
#define REPLAY_SYNC_SEQ  (0UL) /* mcache->seq[0]: recently published seq no */
#define REPLAY_SYNC_SNAP (1UL) /* mcache->seq[1]: last published snap msg (acq-rel) */

/* fd_replay_slot_completed promises that it will deliver at most 2
   frags for a given slot (at most 2 equivocating blocks).  The first
   block is the first one we replay to completion.  The second version
   (if there is) is always the confirmed equivocating block.  This
   guarantee is provided by fd_reasm. */

struct fd_replay_slot_completed {
  ulong slot;
  ulong root_slot;
  ulong storage_slot;
  ulong epoch;
  ulong slot_in_epoch;
  ulong slots_per_epoch;
  ulong block_height;
  ulong parent_slot;

  fd_hash_t block_id;        /* block id (last FEC set's merkle root) of the slot received from replay */
  fd_hash_t parent_block_id; /* parent block id of the slot received from replay */
  fd_hash_t bank_hash;       /* bank hash of the slot received from replay */
  fd_hash_t block_hash;      /* last microblock header hash of slot received from replay */
  ulong     transaction_count;   /* since genesis */

  struct {
    double initial;
    double terminal;
    double taper;
    double foundation;
    double foundation_term;
  } inflation;

  struct {
    ulong lamports_per_uint8_year;
    double exemption_threshold;
    uchar burn_percent;
  } rent;

  /* Reference to the bank for this completed slot. */
  ulong bank_idx;
  ulong bank_seq;
  ulong parent_bank_idx;   /* parent bank's pool index (ULONG_MAX if none) */
  ulong parent_bank_seq;   /* parent bank's app-wide seq    (ULONG_MAX if none) */
  fd_accdb_fork_id_t accdb_fork_id;

  long first_fec_set_received_nanos;      /* timestamp when replay received the first fec of the slot from turbine or repair */
  long preparation_begin_nanos;           /* timestamp when replay began preparing the state to begin execution of the slot */
  long first_transaction_scheduled_nanos; /* timestamp when replay first sent a transaction to be executed */
  long last_transaction_finished_nanos;   /* timestamp when replay received the last execution completion */
  long completion_time_nanos;             /* timestamp when replay completed finalizing the slot */

  int is_leader; /* whether we were leader for this slot */
  ulong identity_balance;

  /* since slot start, default ULONG_MAX */
  ulong vote_success;
  ulong vote_failed;
  ulong nonvote_success;
  ulong nonvote_failed;

  ulong transaction_fee;
  ulong priority_fee;
  ulong tips;
  ulong shred_cnt;

  int    voted;           /* our vote was in the reward cert this block carried */
  ushort voted_rank;      /* our rank in the reward slot's epoch, USHORT_MAX if we are not a voter */
  ushort vote_count;      /* distinct signers of the reward certs this block carried (votes for slot-FD_NUM_SLOTS_FOR_REWARD), USHORT_MAX if unknown */
  ulong  vote_balance;    /* ULONG_MAX if not sampled */
  ushort vote_commission; /* USHORT_MAX if not sampled */

  struct {
    ulong block_cost;
    ulong allocated_accounts_data_size;
    ulong block_cost_limit;
    ulong account_cost_limit;
    ulong pool_idx;
  } cost_tracker;

  fd_block_footer_t footer;
};

typedef struct fd_replay_slot_completed fd_replay_slot_completed_t;

struct fd_replay_slot_dead {
  ulong             slot;
  fd_hash_t         block_id;

  /* Agave can finalize off the certs in a dead block's footer.

     TODO dead blocks short-circuit from parsing out the footer unless
     it's a BHM.  Always read the footer? */

  fd_block_footer_t footer;
};
typedef struct fd_replay_slot_dead fd_replay_slot_dead_t;

struct fd_replay_oc_advanced {
  ulong slot;
  ulong bank_idx;
  ulong bank_seq;  /* fork discriminator of the optimistically-confirmed bank */
};
typedef struct fd_replay_oc_advanced fd_replay_oc_advanced_t;

struct fd_replay_root_advanced {
  ulong     bank_idx;
  ulong     bank_seq;  /* fork discriminator of the rooted bank */
  ulong     slot;
  fd_hash_t bank_hash;
  fd_hash_t block_id;
};
typedef struct fd_replay_root_advanced fd_replay_root_advanced_t;

struct fd_replay_txn_executed {
  fd_txn_p_t txn[ 1 ];
  int is_committable;
  int is_fees_only;
  int is_noop;
  int txn_err;

  /* LONG_MAX if stage was not reached */
  long  tick_parsed;
  long  tick_sigverify_disp;
  long  tick_sigverify_done;
  long  tick_exec_disp;
  long  tick_exec_done;
  long  tick_load_start;
  long  tick_check_start;
  long  tick_exec_start;
  long  tick_commit_start;
  long  tick_commit_end;

  ulong slot;
  ulong bank_seq;
  ulong index_in_slot;
  ulong exec_tile_idx;
  ulong sigverify_exec_tile_idx;
  uint  compute_units_consumed; /* possibly zero if is_committable is zero */
  ulong max_compute_units;
  ulong transaction_fee;
  ulong priority_fee;
  ulong tips;
};
typedef struct fd_replay_txn_executed fd_replay_txn_executed_t;

struct fd_replay_fec_evicted {
  fd_hash_t mr;
  ulong     slot;
  uint      fec_set_idx;
  ulong     bank_idx;
};
typedef struct fd_replay_fec_evicted fd_replay_fec_evicted_t;

/* Only rpc needs to consume this message since the resolv tile holds
   onto a bank reference based on the root, which will never be forced
   to drop its bank reference. */
struct fd_replay_drop_bank_ref {
  ulong bank_idx;
};
typedef struct fd_replay_drop_bank_ref fd_replay_drop_bank_ref_t;

/* The replay tile broadcasts fd_replay_snap_start_t
   (REPLAY_SIG_SNAP_START) just before starting snapshot creation.
   Replay keeps the bank's epoch credits pinned in memory until the
   snapshot is done. */

struct fd_replay_snap_start {
  ulong       bank_idx;
  ulong       base_slot;
  ulong       slot;   /* ==base_slot implies full snapshot, else incremental */
  fd_pubkey_t leader; /* leader of slot, written to the manifest for Agave */
};
typedef struct fd_replay_snap_start fd_replay_snap_start_t;

/* fd_replay_final_cert carries the finalization cert parsed out of an
   Alpenglow block footer. */
struct fd_replay_final_cert {
  ulong     slot;     /* the block whose footer carried the cert */
  uint      cert_cnt;
  ag_cert_t certs[ 2 ];
};
typedef struct fd_replay_final_cert fd_replay_final_cert_t;

struct fd_replay_leader_footer {
  ulong             slot;
  fd_block_footer_t footer;
};
typedef struct fd_replay_leader_footer fd_replay_leader_footer_t;

struct fd_replay_next_leader {
  ulong slot;
  ulong next_leader_slot;
};
typedef struct fd_replay_next_leader fd_replay_next_leader_t;

struct fd_replay_slot_states {
  ulong                 cnt;
  fd_sched_slot_state_t states[ FD_SCHED_SLOT_STATE_MAX ];
};
typedef struct fd_replay_slot_states fd_replay_slot_states_t;

/* fd_txnref 是交易字节引用环上的一条记录。replay 每解析出一笔交易就发布
   一条，字节不进环：读者按 txn_idx 去 sched arena 的 txn_pool 里取，靠
   version 判定槽里是否仍是这笔交易（seqlock）。

     txn_idx      txn_pool 下标
     version      写侧刚写入的稳定版本号（偶数、非 0）
     slot         交易所在 slot
     in_slot_idx  区块内序号 */

/* 字段顺序就是跨进程契约（读者侧镜像在 crates/fd/src/layout.rs）。ADR 0059 定的顺序是
   slot 在 8、in_slot_idx 在 16、version 在 24；顺序错了读者只会看到大面积 seqlock 冲突，
   两侧各自的单测都发现不了，只能靠下面的偏移断言把错误挡在编译期。 */
struct fd_txnref {
  ulong txn_idx;     /* 0 */
  ulong slot;        /* 8 */
  ulong in_slot_idx; /* 16 */
  ulong version;     /* 24 */
};
typedef struct fd_txnref fd_txnref_t;

/* 环深取 4096：不得小于单个 FEC set 能解出的最大交易数 478，且必须是 2 的幂。 */
#define FD_TXNREF_DEPTH (4096UL)

FD_STATIC_ASSERT( sizeof(fd_txnref_t)==32UL,               txnref_layout );
FD_STATIC_ASSERT( offsetof(fd_txnref_t,txn_idx)==0UL,   txnref_txn_idx_off );
FD_STATIC_ASSERT( offsetof(fd_txnref_t,slot)==8UL,      txnref_slot_off );
FD_STATIC_ASSERT( offsetof(fd_txnref_t,in_slot_idx)==16UL, txnref_in_slot_idx_off );
FD_STATIC_ASSERT( offsetof(fd_txnref_t,version)==24UL,  txnref_version_off );

/* fd_txn_pool_layout 把「交易池在哪」告诉外部读者。布局只能由验证器在运行
   时写入：池偏移随配置与代码双重变化，复刻 arena 布局算术等于维护第二份
   真相。magic 为 0 表示 replay tile 还没写；读者据此重试而不是报错。

   偏移相对工作区基址（= .wksp 文件内的绝对偏移），因此本对象必须与 sched
   arena 在同一个工作区（都是 `replay` 工作区）。 */

#define FD_TXN_POOL_LAYOUT_MAGIC (0xF17EDA2C74A0B001UL) /* 低 8 位是布局版本 */

struct fd_txn_pool_layout {
  ulong magic;
  ulong txn_pool_off;    /* 工作区文件内偏移 */
  ulong stride;          /* sizeof(fd_txn_p_t) */
  ulong depth;
  ulong txn_version_off; /* 工作区文件内偏移 */
  ulong rec_sz;          /* fd_txnref_t 尺寸 */
  ulong _reserved[ 2 ];
};
typedef struct fd_txn_pool_layout fd_txn_pool_layout_t;

/* 布局对象同样是跨进程契约，偏移断言与读者侧 crates/fd/src/layout.rs 的断言一一对应。 */
FD_STATIC_ASSERT( sizeof(fd_txn_pool_layout_t)==64UL,                    txn_pool_layout_size );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,magic)==0UL,            txn_pool_layout_magic_off );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,txn_pool_off)==8UL,     txn_pool_layout_pool_off );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,stride)==16UL,          txn_pool_layout_stride_off );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,depth)==24UL,           txn_pool_layout_depth_off );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,txn_version_off)==32UL, txn_pool_layout_ver_off );
FD_STATIC_ASSERT( offsetof(fd_txn_pool_layout_t,rec_sz)==40UL,          txn_pool_layout_rec_sz_off );

union fd_replay_message {
  fd_replay_slot_completed_t  slot_completed;
  fd_replay_slot_dead_t       slot_dead;
  fd_replay_root_advanced_t   root_advanced;
  fd_replay_oc_advanced_t     oc_advanced;
  fd_poh_reset_t              reset;
  fd_became_leader_t          became_leader;
  fd_replay_txn_executed_t    txn_executed;
  fd_replay_fec_evicted_t     reasm_evicted;
  fd_replay_drop_bank_ref_t   drop_bank_ref;
  fd_replay_leader_footer_t   leader_footer;
  fd_replay_next_leader_t     next_leader;
  fd_replay_slot_states_t     slot_states;
};

typedef union fd_replay_message fd_replay_message_t;

#endif /* HEADER_fd_src_discof_replay_fd_replay_tile_h */
