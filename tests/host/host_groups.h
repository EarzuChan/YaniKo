#pragma once

// 各组返回失败数，装载组另需启动 ACG 子进程
int runLoadAcgChild(const char* yknPath);
int runLoadInstancesTests(const char* selfExe);
int runHotswapRoutingTests();
int runDevCandidatesTests();
int runThreadBindingTests();
int runSpaceAccessTests();
int runBindingContractsTests();
int runTransactionsTests();
int runRetirementTests();
int runDevSavesTests();
int runExecutionEligibilityTests();
int runConstructionTests();
int runRepresentationTests();
int runConcreteTests();
int runCandidateViewTests();
int runSignaturesTests();
int runArtifactsTests();
int runDevRecoveryTests();
int runCoroutineCompletionTests();
int runCoroutineSchedulerTests();
int runCoroutineWitnessTests();
int runCoroutineExecutionTests();
int runCoroutineFfiTests();
int runCoroutineLifecycleTests();
int runCoroutineHotSwapTests();
int runCoroutineStructureTests();
int runHotSwapBMatrixTests();
