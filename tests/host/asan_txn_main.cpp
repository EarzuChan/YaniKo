#include "batch7_txn_scenarios.hpp"

#include <string>

/* S06 确定性复现：运行时核心与 VM 以 AddressSanitizer 编译，回滚记录若写入已释放的复合值根或退役导入槽即报告 heap-use-after-free */
int main(int argc, char** argv) {
    yk_vm_install();
    std::string which = (argc >= 2) ? argv[1] : "all";
    if (which == "all" || which == "root") {
        std::cerr << "[asan] S06 destroyed value root rollback\n";
        b7txn::runDestroyedValueRootRollback();
    }
    if (which == "all" || which == "importer") {
        std::cerr << "[asan] S06 unreachable retired importer rollback\n";
        b7txn::runUnreachableRetiredImporterRollback();
    }
    std::cerr << "[asan] S06 rollback record lifetime failures: " << b7::failures() << "\n";
    return b7::failures() == 0 ? 0 : 1;
}
