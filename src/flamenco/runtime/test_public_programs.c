#include "fd_public_programs.h"

/* 表里的字节以 base58 为准：用运行时的 base58 解码回验，避免手写字节出错
   导致「明明配了却永远不命中」这种静默故障。 */

static void
check( char const *        base58,
       fd_pubkey_t const * key ) {
  uchar decoded[ 32UL ] = { 0 };
  FD_TEST( fd_base58_decode_32( base58, decoded ) );
  FD_TEST( fd_memeq( decoded, key->uc, 32UL ) );
  FD_TEST( fd_pubkey_is_public_program( key ) );
}

int
main( int     argc,
      char ** argv ) {
  fd_boot( &argc, &argv );

  check( "TokenkegQfeZyiNwAJbNbGKPFXCWuBvf9Ss623VQ5DA", &fd_public_token_program_id            );
  check( "TokenzQdBNbLqP5VEhdkAS6EPFLC1PHnBqCXEpPxuEb", &fd_public_token_2022_program_id       );
  check( "ATokenGPvbdGVxr1b2hvZbsiqW5xWH25efTNsLJA8knL", &fd_public_associated_token_program_id );
  check( "MemoSq4gqABAXKb96qnH8TysNcWxMyWCqXgDLGmfcHr", &fd_public_memo_v3_program_id          );
  check( "Memo1UhkJRfHyvLMcVucJwxXeuD728EqVDDwQDxFMNo", &fd_public_memo_v1_program_id          );

  /* 数组与具名常量同源：逐项相等，且没有重复项。 */
  fd_pubkey_t const * named[ FD_PUBLIC_PROGRAM_CNT ] = {
    &fd_public_token_program_id,
    &fd_public_token_2022_program_id,
    &fd_public_associated_token_program_id,
    &fd_public_memo_v3_program_id,
    &fd_public_memo_v1_program_id,
  };
  for( ulong i=0UL; i<FD_PUBLIC_PROGRAM_CNT; i++ ) {
    FD_TEST( fd_memeq( named[ i ]->uc, fd_public_program_ids[ i ].uc, 32UL ) );
    for( ulong j=i+1UL; j<FD_PUBLIC_PROGRAM_CNT; j++ )
      FD_TEST( !fd_memeq( named[ i ]->uc, named[ j ]->uc, 32UL ) );
  }

  /* 执行表之外的原生程序：base58 回验，且必须被判为原生程序。 */
  char const * native_b58[ FD_NATIVE_RUNTIME_PROGRAM_CNT ] = {
    "Stake11111111111111111111111111111111111111",
    "StakeConfig11111111111111111111111111111111",
    "Config1111111111111111111111111111111111111",
    "Feature111111111111111111111111111111111111",
    "AddressLookupTab1e1111111111111111111111111",
    "Sysvar1111111111111111111111111111111111111",
    "NativeLoader1111111111111111111111111111111",
  };
  for( ulong i=0UL; i<FD_NATIVE_RUNTIME_PROGRAM_CNT; i++ ) {
    uchar decoded[ 32UL ] = { 0 };
    FD_TEST( fd_base58_decode_32( native_b58[ i ], decoded ) );
    FD_TEST( fd_memeq( decoded, fd_native_runtime_program_ids[ i ].uc, 32UL ) );
    FD_TEST( fd_pubkey_is_native_runtime_program( &fd_native_runtime_program_ids[ i ] ) );
    /* 两类互不相交：原生程序不会被当成公共程序。 */
    FD_TEST( !fd_pubkey_is_public_program( &fd_native_runtime_program_ids[ i ] ) );
  }
  /* 三方程序必须两条判据都为 0。 */
  uchar pamm[ 32UL ] = { 0 };
  FD_TEST( fd_base58_decode_32( "pAMMBay6oceH9fJKBRHGP5D4bD4sWpmSwMn52FMfXEA", pamm ) );
  FD_TEST( !fd_pubkey_is_native_runtime_program( (fd_pubkey_t const *)pamm ) );
  FD_TEST( !fd_pubkey_is_public_program( (fd_pubkey_t const *)pamm ) );

  /* 非公共程序（这里用 native loader 与一个任意 key）必须判为 0。 */
  uchar not_public[ 32UL ] = { 0 };
  FD_TEST( !fd_pubkey_is_public_program( (fd_pubkey_t const *)not_public ) );
  FD_TEST( !fd_pubkey_is_native_runtime_program( (fd_pubkey_t const *)not_public ) );
  FD_TEST( fd_base58_decode_32( "BPFLoaderUpgradeab1e11111111111111111111111", not_public ) );
  FD_TEST( !fd_pubkey_is_public_program( (fd_pubkey_t const *)not_public ) );

  FD_LOG_NOTICE(( "pass" ));
  fd_halt();
  return 0;
}
