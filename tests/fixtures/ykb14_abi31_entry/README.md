# 挂起入口开放前的产物

在 `0d09db4` 的独立 Windows x64 Release 源码树中构建工具链。使用该版 `yani build previous.yk --bytecode`、`yani build previous.yk --aot --target x64` 和 `yani pack previous.yk --target x64` 的原始输出。同步入口和普通挂起函数共存，三个产物均由该版 `yani-host` 成功执行。

字节码 14.0、运行时 ABI 31，归档 v1、清单与 Typed HIR 节各 v2。保留完整样本用于冷装载、热替换和归档内各节的拒绝测试。

| 文件 | SHA-256 |
| --- | --- |
| previous.yk | 538FD37990D7E63CCBF0C4AE27B3341882C076B5BCCE07865F461C7EC56CBE11 |
| previous.ykb | DAE413EDB25D1CDE4916448D06E221E32A21CCD45BA6BD5CF9C8E702E60CE25B |
| previous.ykn | 64A16E254F7E6474426CC72AEEC795F4E11C9091549E91DB5895A9AE073A2480 |
| previous.yklib | 40084BF9983510F1DCB8A998A1147E63C8FF5526EC2710D0103338A419DA31E3 |
