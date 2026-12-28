# 擦除版空列表

用 M6ex2.0 签收工作树的基线工具（未开启实验）在 Windows x64 Release 从 empty.yk 分别执行 `yani build` 的 `--bytecode` 和 `--aot`，保留原始字节。产物使用字节码 12.0 和 ABI 29。make 返回空列表，旧版没有记录构造实参。新工具须在执行前拒绝，包括直接冷装、VM 热替换和嵌入外层格式仍为 1 的当前包。

| 文件 | SHA-256 |
| --- | --- |
| empty.yk | AE27FE7978F695E520773B650A5654F968A5B20909C09935DFC008F3CC4821A9 |
| empty.ykb | 6D5F8AD18190D9D3D7496AD4889C917939A4EB9058454115BF6FBCD6AD89C6B8 |
| empty.ykn | 68B4173F98763C02470B52369D1FC78BCBBD7634C351820C1C1AB8667F5B0D8E |
