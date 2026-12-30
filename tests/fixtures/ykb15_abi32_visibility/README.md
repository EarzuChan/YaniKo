# M7 迁移样本

在 `c04a2f1` 的 Windows x64 Release 工具链上，从同目录的 `annotated.yk` 分别执行 `yani build --bytecode`、`yani build --aot --target x64` 和 `yani pack --target x64`，并用同版宿主验证。保留当时的隐式内部成员与入口，供冷装载、归档和热替换拒绝测试使用。

字节码 15.0、运行时 ABI 32、归档 v1，清单和 Typed-HIR 节均为 v2。勿用新编译器重建。

| 文件 | SHA-256 |
| --- | --- |
| annotated.yk | 978177BF348B343E3BA168BC1967BC1100AF859B7F6EEB5E555EA295C5A1EBB3 |
| annotated.ykb | 06E099FF45D8DD3F09C06EE691D69C2B8C45968B5E220FEFC9F1E38079350845 |
| annotated.ykn | B5F773A0A46BEB2448042402A9EB3DF79C9F0B0FD0E2589A224FA32FA42A5C68 |
| annotated.yklib | FA56492A6EDA637FC9F41BE6A8F3FD6A04831810E2C072063D30743098E2B48B |
