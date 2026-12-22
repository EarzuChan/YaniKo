#ifndef YK_TESTS_HOST_BATCH7R_TESTS_H
#define YK_TESTS_HOST_BATCH7R_TESTS_H

/* 第七批续修回归（D9 ~ D12、T01 ~ T05 与开发服务收敛），各函数返回本组失败数 */
int runBatch7rEligibilityTests();
int runBatch7rCtorTests();
int runBatch7rRepTests();
int runBatch7rViewTests();
int runBatch7rSigTests();
int runBatch7rArtifactTests();
int runBatch7rDevTests();
int runHotSwapBMatrixTests();

#endif
