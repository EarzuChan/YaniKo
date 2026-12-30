# C++20 宿主驱动挂起函数

[完整示例](../../../tests/coroutine/workflow.cpp)只包含公开的 [bind.hpp](../../../include/yaniko/bind.hpp) 和系统头。它用同一组脚本验证 VM、纯 AOT 和两种混跑方向。纯 AOT 宿主只链接 `ykrt_core`。使用字节码时还需链接 `ykrt_vm`，并在创建空间前调用 `yk_vm_install()`。

## 从脚本返回宿主

先登记挂起原生函数，再装载标准库、`coro_io` 和 `coro_ui`。下面是一次下载的登记与启动片段。实际应用要检查每次登记和装载返回的状态。

```cpp
yk::Space space;
auto token = space.async<int64_t, std::string>([](const std::string& bytes) {
    return static_cast<int64_t>(bytes.size());
});
auto pauseStatus = space.bind_suspend<void()>("steps.pause", [](yk::SuspendCall<void>& call) {
    return call.yield();
});
auto waitStatus = space.bind_suspend<int64_t(uint64_t)>("steps.wait", [token](auto& call, uint64_t id) {
    return id == token.id() ? call.await(token) : YK_ERR_INVALID_ARG;
});

// 检查登记结果并按依赖顺序装载映像后再启动
auto task = space.start<int32_t>("coro_ui", "displayResult", token.id());
```

这里的 `start` 一直执行到第一次挂起或任务结束。结果为零、空引用或 `Unit` 也可能表示正常完成。通过 `task.state()` 区分就绪、等待和终态。

每次原生回调只选择一次操作。同步完成用 `call.complete(value)`，无返回值时用 `call.complete()`。返回 `Unit` 的回调还可用 `call.yield()` 或 `call.delay(ms)`。等待异步结果时返回 `call.await(token)`。回调上下文和借入的实参只在本次回调内有效。

## 投递、恢复和取消

工作线程只带走凭据副本和独立的宿主数据。载荷不能包含借用视图、空间、任务句柄或脚本对象。自定义载荷的字段和析构行为由宿主保证。工作线程可以调用 `token.post(std::move(bytes))` 并检查返回状态。若需在投递失败后继续持有数据，传入 `std::unique_ptr<std::string>` 左值，成功时它才被清空。重复投递或空间已销毁会被拒绝。空间线程创建了凭据但决定不再等待时，在等待接管前调用 `space.abandon(token)`。

在原线程把 `space.completion_event()` 返回的借用事件加入等待集合。不要关闭或重置它。`space.next_timeout()` 会接收通知并返回等待毫秒数。有就绪任务时返回零，此时应立即驱动。事件触发或等待超时后都要调用 `space.pump(budget)`，也可用 `task.step()` 只驱动一个任务。预算为零时只接收通知。上例中的字节数转换在原线程消费完成时执行。

改用[结构化下载](../../../tests/coroutine/coro_ui/src/Ui.yk)时，将启动函数名改为 `displayStructured`。只驱动父任务无法执行排队的子任务。继续用 `space.pump`，或在生产线程能独立投递后，由原线程调用 `task.run()` 驱动至终态。

`run()` 按空间就绪顺序调度，使用系统时钟和完成事件阻塞等待，只返回目标树的执行状态。其他根任务也可能在此期间结束。对失败任务再次调用 `run()` 或查询结果，会恢复该树首次失败的诊断。取消时返回 `YK_OK`，再查 `task.state()`。自定义时钟需要推进时返回 `YK_ERR_DENIED`，宿主可以继续分步驱动。

某棵任务树失败并完成清理时，`pump` 停止本轮驱动并抛出 `yk::HostError`。需要保留步数时用 `space.try_pump(budget, steps)`，失败的这一步也计入 `steps`。其余就绪任务可在处理错误后继续驱动。

组件销毁时显式调用 `task.cancel()`，继续驱动到终态。若取消与完成同时待处理，取消优先，载荷仍会归还。任务句柄析构或 `release()` 只分离句柄，空间继续管理未结束的任务。凭据析构只释放生产端引用。

## 类型和生命周期

- 按名字启动时返回类型由 `start<R>` 指定，参数按实际 C++ 类型推导。重复调用可以先 `space.resolve_suspend<int32_t(uint64_t)>("coro_ui", "displayResult")`，再用句柄的 `start(id)`。显式句柄沿用声明中的参数类型。
- 动态绑定的结构体和枚举从当前空间查询类型映射。空间已归属其他线程时，`yk_space_try_get_host_context` 和 `try_start` 返回 `YK_ERR_DENIED`，错误信息不会读取所属线程的缓冲区。
- 按名调用或启动时，空间在解析成功后去重登记[隐式绑定](../../adr/batch8/7：宿主导出调用与闭包签名契约.md)。即使随后的实参校验失败或任务首次执行就触发 `panic`，绑定仍保护热替换契约。释放任务或显式函数句柄不解除它。可用 `space.unbind_call<int32_t(uint64_t)>("coro_ui", "displayResult")` 解除，否则保留到空间销毁。
- 挂起函数值用 `yk::SuspendFn<R(Args...)>`，带接收者时用 `yk::SuspendReceiverFn`，接收者占首个参数。可空形式分别为 `yk::NullableSuspendFn`、`yk::NullableSuspendReceiverFn`。同步的接收者闭包用 `yk::ReceiverFn` 和 `yk::NullableReceiverFn`，同样把接收者传入首个参数。
- 短期借用的挂起函数值可用 `space.start(fn, args...)` 启动，持有 `yk::Rooted<yk::SuspendFn<...>>` 时可直接用 `root.start(args...)`。
- 仅在 `YK_TASK_DONE` 时读取 `task.result()`。返回的借用视图或裸引用由任务保活至句柄释放。更长时间持有时，字符串可读作 `std::string`，引用可直接指定 `yk::Rooted<T>` 为结果类型，值类型可另建 `space.value_root(value)`。`Rooted` 只能保活 GC 对象，字符串的字符地址和 `std::string_view` 不能用作根。自定义类型沿用[宿主契约](../../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)。
- `Unit?` 用 `yk::ValueNullable<void>` 表示，仅含一字节的存在标志。零表示空值，非空时无需另存数据。
- 内联数组 `std::array<T, N>` 和值可空 `yk::ValueNullable<T>` 整体按脚本布局传递。独立参数中的 `std::string_view`、`yk::Ref<Tag>` 等自动转换不适用于内嵌元素。比如 `InlineArray<String?, 1>` 用 `std::array<YkString*, 1>`，可空函数引用用 `yk::NullableSuspendFn`。自定义静态签名对应的字段、大小与对齐由宿主保证。
- 按名称、函数句柄或闭包启动任务时，若实参包含需转换为脚本字符串的宿主文本，SDK 在打包前临时保护其他实参中的借用引用。静态签名包装可表示单个引用，也可表示脚本构造的复合值及其可空值、内联数组。此时 `yk_call_arg_root_create` 按实际签名与实参大小核验布局和保活需求。调用前的求值阶段仍由宿主保证借用有效。作为宿主文本传入的字符在整个打包期间也必须有效。若 `std::string_view` 或 `const char*` 借自脚本字符串，应保留对应的任务句柄或 `YkString*` 的根，或先复制到 `std::string`。
- 返回状态的 `try_start` 在首次执行发生 `panic` 时仍可能交付终态句柄。抛出 `yk::HostError` 的 `start` 会自动释放该句柄。原生回调或结果转换抛出的 C++ 异常在回调边界转成失败，任务进入 `YK_TASK_PANICKED`。

## 关闭空间

在所属线程先释放宿主持有的任务句柄、函数句柄和显式根。这些对象的 `release()` 失败时保留所有权，可在原线程重试。仅[生产端凭据](../../adr/batch9/2：宿主调度与异步完成.md)可跨线程并在空间销毁后继续持有。

趁清理所需的宿主资源仍有效，显式调用 `space.destroy()` 并检查状态。若取消清理触发 `panic`，其他任务仍会退出。调用方仍持有空间，空间继续持有未被等待接管的登记。处理错误后[重试关闭](../../adr/batch9/5：任务亲和性与空间关闭.md)，已退出的清理不会重放。析构、`reset()` 或移动赋值时若销毁旧空间失败，SDK 会调用 `std::terminate()`。
