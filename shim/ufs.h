#pragma once
void test_ufs(void);
#if defined(BOARD_ROSEMARY)
int ufs_mark(uint64_t stage_no, uint64_t a, uint64_t b, uint64_t c);
int ufs_chan(void);
int ufs_mark_ok(void);
int ufs_failcode(void);
uint32_t ufs_host_hcs(void);
#endif
