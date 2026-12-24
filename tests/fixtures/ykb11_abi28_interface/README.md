# 泛型接口默认方法的旧调用契约

Windows x64 Release，基线 `976b3af`。改动生成端之前，分别用 `yani build typed.yk --bytecode` 和 `yani build typed.yk --aot` 生成，保留原始字节。旧版 VM 和 AOT 都输出 `true`，显式声明为 Item 的变量读到了 String。当前编译器须拒绝源码，运行时须在装载或热替换时拒绝旧产物。

| 文件 | SHA-256 |
| --- | --- |
| typed.yk | 8A751DA1722F43AB0986AACD0CB79D0050F89DBA90B9797B34C82E077EBD39B4 |
| typed.ykb | D3946B44EAAF659E04367D28A3FE150ECDA3982CAC15BB09F5143CAEEB68250A |
| typed.ykn | 006C8A8310E629618104B3165ECCE6C4948612C110D96900690ECDD8B6F5893C |
