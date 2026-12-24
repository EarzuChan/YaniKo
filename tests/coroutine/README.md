# 协程底座验证

M7.0 原型的测试与基准，对象是 `ykrt/coro/` 与 core、VM 中的执行状态切换。目前只能在 Linux AArch64 运行，不属于 Windows 默认构建，也不表示 YaniKo 支持 Linux。结论与 Windows 待验项见 [M7.0 原型记录](../../docs/proj/m7/prototype.md)。

## 运行

需要 xmake 与 clang（实测 21）。

```sh
xmake f -p linux -a arm64 -m debug --toolchain=clang
xmake build coroutine_tests
build/linux/arm64/debug/coroutine_tests            # 全部；参数为用例名前缀，可给多个
YK_GC_STRESS=1 build/linux/arm64/debug/coroutine_tests script_ hot_replace_
```

优化构建把 `debug` 换成 `release`。消毒器用 xmake 自带策略。各变体共用 debug 输出目录，切换时须以 `-r` 全部重编：

```sh
xmake f -c -p linux -a arm64 -m debug --toolchain=clang --policies=build.sanitizer.address
xmake build -r coroutine_tests
```

`undefined`、`thread` 同理。ASan 目标默认关闭“返回后使用”检测，它与运行时的栈余量判断冲突。TSan 在实测的 glibc 2.44 上不支持任何 `longjmp`，须避开触发 `panic` 的 `script_` 用例；这与协程无关。基准为 `xmake build coroutine_benchmark`，用 release 配置，取多次运行的中位数。

## 真实与替身

| 部分 | 来源 |
| --- | --- |
| 编译器、VM、GC、热替换、模块装载与契约核验 | 仓库正式源码 |
| AOT 模块 | 正式 `ykc` 输出的 C11，由 clang 编译后静态链接 |
| `.ykn` 映像的映射与校验 | 替身 [linked_images.c](linux/linked_images.c)，按模块名取描述符 |
| 原生回调蹦床、`@External` 的 DLL 装载 | 不提供，调用即失败 |
| Win32 线程、原子与文件接口 | [linux/include/windows.h](linux/include/windows.h) 只覆盖运行时引用到的声明 |
| 挂起原语 `yieldNow`、`awaitInt` 等 | 测试宿主绑定，不是标准库 API |
| 作用域清理登记 | 夹具用 `guarded` 手动登记；语言的 `defer`、`use` 尚未接入取消 |

`linux/` 只放本平台的驱动与后端测试。`*_tests.cpp` 不含平台代码；迁到 Windows 时须把 `script_host.cpp` 的 AOT 装载换成真实 `.ykn`，并替换基准中读取内存的部分。
