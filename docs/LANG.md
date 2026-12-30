# YaniKo 语言规范

> **凡未在本文档明文列出的 Kotlin 语法与特性，YaniKo 一律视为不支持。**
>
> 已列出特性的细节语义（重载决议、类型推断、成员与扩展的优先级、初始化顺序等）未写明时：实现者先列出若干选项及利弊请主人裁决，并把裁决结果补进本文档；无法询问主人时，以 Kotlin 语言规范为准。
>
> 本文只规定“写出来长什么样、运行起来什么意思”。实现方式看代码，取舍理由看 [adr/](./adr/)。

## 1. 与 Kotlin 的差异总表

| 类别 | 内容 |
| --- | --- |
| **保留** | `fun` / `val` / `var`；`class`、`data class`、`interface`（含默认方法）、`sealed interface`、`fun interface`、`object` 与对象表达式 `object : I { }`；主构造、次构造 `constructor`、`init`、`lateinit`；类委托与属性委托 `by`；扩展函数/属性；带接收器的函数类型、尾随 Lambda、`it`；`inline` / `noinline` / `crossinline` 与内联 Lambda 的非局部返回；标签 `break@` / `continue@` / `return@`；具名/默认参数、`vararg` 与展开 `*`、`infix fun`；`if` / `when` 表达式、`when (val x = ...)`；`is` / `as` / `as?` 与智能转换（含局部 `var`）；`?.` / `?:` / `!!`；解构声明；区间 `..` / `..<` / `until` / `downTo` / `step`；位运算中缀函数 `and` / `or` / `xor` / `inv()` / `shl` / `shr` / `ushr`；`++` / `--`；字符串模板与原始字符串；`operator fun`、`const val`、`typealias`、`annotation class`、`@DslMarker`、`@PublishedApi`、`this@Label`；基础类型名（`Int`、`Long`、`Double`、`Boolean`、`String`、`Unit`、`Nothing`……）与字面量规则；`Array<T>` / `arrayOf`、`listOf` / `mutableListOf` / `mapOf` 等集合 API 与 `use { }`；无父类型的匿名对象 `object { ... }`；局部类型声明 |
| **改动** | `Char` 是 4 字节 Unicode 标量值（Kotlin 为 UTF-16 码元）；窄整数运算各自封闭（`Byte + Byte -> Byte`，Kotlin 升格为 `Int`）；`String` 内部为 UTF-8 且不支持 `s[i]`；标识符只允许 ASCII（Kotlin 允许 Unicode）；`enum` 不带 `class` 且支持带负载变体；伴生写 `companion { }`；用 `namespace` 代替 `package`；`++` / `--` 只能作语句；嵌套可空合并；`?.` / `?:` / `!!` 同样作用于 `Result`；`Any` 改为 `AnyRef` 且只包含引用类型（值类型需显式 `Boxed(x)`），`T : AnyRef` 表示“引用类型”而非 Kotlin `T : Any` 的“非空”；`Array<T>` 对值类型同样零装箱连续平铺且实现只读 `List<T>`，`Array` / `ArrayList` / `HashSet` / `HashMap` 的 `==` 统一按元素内容判等（对象身份用 `===`）；struct 与 `enum` 默认逐字段相等；自定义 `equals` 的参数为本类型而非 `Any?`，且不写 `override`；闭包（含函数引用）一律按引用身份判等，`::foo == ::foo` 为 `false`；`sealed` 只能修饰接口；泛型不擦除值类型实参（`a is Boxed<Int>` 可判定），`x is T` 直接可用，不需要 `reified` |
| **新增** | 值类型 `struct` / `data struct`、`mutating fun`、内联定长数组 `InlineArray<T, N>`、零拷贝切片 `Slice<T>` / `MutableSlice<T>`、零值初始化 `zeroed<T>()`、指针宽度整数 `NInt` / `NUInt`、后缀错误传播 `expr?`、`defer`、`AnyValue` 约束、`Boxed` 与 `toAny()`、内置属性 `@Native` / `@External` / `@Pointer` / `@MutablePointer` / `@WideString` / `@CString` / `@Align` |
| **删除** | 类继承（`open` / `abstract` / `super` / `protected`）、`sealed class`、`try` / `catch` / `throw` / `finally`、`reified`、型变 `in` / `out` / 星投影、反射（`::class`、`KProperty`、`::x.isInitialized`）、`inner` 类、`IntArray` 等专用数组类、反引号标识符 |

接口方法重写不支持 Kotlin 的返回类型协变。多接口继承按形参位置确定默认实参来源，见 [§4.5](#45-interface)。

## 2. 词法

- **源文件**：YaniKo 源文件（俗称 YaniKode）后缀为 `.yk`，UTF-8 无 BOM。
- **标识符**：只允许 ASCII 字母、数字、`_`，不能以数字开头。
- **注释**：`//` 行注释、`/* */` 块注释（可嵌套）、`/** */` 文档注释。
- **断句**：换行即语句结束，同一行写多条语句才需要 `;`。以下情况自动续行：
  - 括号 `(` `[` `{` 尚未闭合；
  - 行尾是二元运算符、`,`、`=`、`->`、`.`；
  - 下一行以 `.`、`?.`、`?:`、`&&`、`||` 开头。
  - 下一行以 `+` / `-` 开头**不**续行（视为一元运算）。
  - 中缀函数名（如 `shl`、`to`）必须与左操作数写在同一行，写在下一行行首时视为新语句。
  - 尾随 Lambda `{ ... }` 在块级代码中必须与被调表达式/函数名写在同一行；跨行出现的 `{ ... }` 视为下一条独立语句（在括号 `(` `[` 内按自动续行规则忽略换行）。

### 2.1 字面量

| 类别 | 写法 | 类型规则 |
| --- | --- | --- |
| 整数 | `123`、`0xFF`、`0b1010`、`1_000_000`（无八进制） | 有期望类型时可为放得下的 `Byte` / `Short` / `Int` / `Long` / `NInt`；无期望类型时放得下为 `Int`，否则为 `Long` |
| 整数后缀 | `L` → `Long`（不允许小写 `l`）；`u` / `U` → 无符号；`uL` / `UL` → `ULong` | 无后缀字面量**不能**赋给无符号类型（`val b: UByte = 1` 报错，写 `1u`）。带 `u` 时按期望类型适配为 `UByte` / `UShort` / `UInt` / `ULong` / `NUInt`；无期望类型时为 `UInt`，放不下为 `ULong` |
| 浮点 | `1.0`、`.5`、`1e10`、`2.5e-3` | 一律为 `Double`；`val f: Float = 1.0` 报错；整数字面量不能赋给浮点类型（`val d: Double = 1` 报错） |
| 浮点后缀 | `f` / `F` → `Float` | `1f`、`1.0f`、`1e3f` |
| 字符 | `'a'` | 转义 `\t \b \n \r \' \" \\ \$ \uXXXX`，另加 `\u{1F600}`（任意 Unicode 标量值） |
| 字符串 | `"..."`；原始字符串 `"""..."""`（不处理转义，可跨行，常配合 `trimIndent()`） | 均支持模板 `"$name"`、`"${expr}"`；任何类型都可插值（调用其 `toString()`） |
| 其他 | `true`、`false`、`null` | |

字面量超出目标类型范围时编译报错。

负号紧贴整数字面量时（如 `-128`、`-2147483648`、`-9223372036854775808`），负号与字面量合并为一个字面量后再检查范围，因此各类型的最小值都能直接书写。

各数值类型提供边界常量，写法与含义同 Kotlin：整数类型的 `MIN_VALUE` / `MAX_VALUE`；`Float` / `Double` 的 `MIN_VALUE`（**最小正数**，不是最小值）、`MAX_VALUE`、`NaN`、`POSITIVE_INFINITY`、`NEGATIVE_INFINITY`，如 `Int.MIN_VALUE`、`Double.NaN`。

### 2.2 关键字

| 类别 | 列表 |
| --- | --- |
| 硬关键字（不可作标识符） | `fun` `val` `var` `const` `struct` `class` `enum` `interface` `object` `companion` `typealias` `namespace` `import` `if` `else` `when` `for` `in` `while` `break` `continue` `return` `defer` `is` `as` `null` `true` `false` `this` `suspend` |
| 软关键字（仅特定位置有意义） | `public` `internal` `private` `override` `data` `sealed` `mutating` `operator` `infix` `inline` `noinline` `crossinline` `vararg` `lateinit` `constructor` `annotation` `by` `get` `set` `init` `field` `it` `where` |
| 保留（暂不使用，不可作标识符） | `try` `catch` `throw` `finally` `super` `open` `abstract` `reified` `protected` `new` `unsafe` |

`yield`、`async` 和 `await` 是普通标识符，允许用户声明、导入与遮蔽。调用按现有规则解析，名称本身没有挂起语义。

## 3. 类型

### 3.1 基础类型

| 类型 | 说明 |
| --- | --- |
| `Byte` `Short` `Int` `Long` | 8 / 16 / 32 / 64 位有符号整数 |
| `UByte` `UShort` `UInt` `ULong` | 8 / 16 / 32 / 64 位无符号整数 |
| `NInt` `NUInt` | 指针宽度有符号/无符号整数（Windows 64 位下为 64 位，同 C# 的 `nint` / `nuint`） |
| `Float` `Double` | 32 / 64 位 IEEE 754 浮点 |
| `Boolean` | 1 字节，取值 0 / 1 |
| `Char` | Unicode 标量值，4 字节；`c.code` 得到 `Int`，构造与运算见下文 |
| `String` | 不可变字符串，GC 堆对象，内部 UTF-8 并在末尾额外保留 `\0`；`length` 按 UTF-8 字节计；访问规则见下文 |
| `Unit` | 无返回值，属于 `AnyValue`；唯一值写作 `Unit`（可组成 `Unit?`、`Result<Unit, E>`） |
| `Nothing` | 不会返回（`panic(...)`、`return`、`break`、`continue` 表达式的类型），可赋给任何类型；无期望类型的 `null` 字面量类型为 `Nothing?` |
| `InlineArray<T, N>` | 编译期定长内联数组，值类型，`N` 为编译期整数常量（`N >= 1`）；布局同 C 数组；`a[i]` 越界 `panic` |
| `Array<T>` | 运行期定长连续数组，GC 堆引用类型（final），实现只读 `List<T>` 并支持 `a[i] = v`；值类型元素零装箱平铺；`a.size >= 0`，越界 `panic` |

除 `String` 与 `Array<T>` 为 GC 堆引用类型外，其余上表类型全部是值，不装箱；`Int?` 等可空形式见 3.3。

> Win32 对照提示：Win32 的 `LONG` / `DWORD` 是 32 位，对应 `Int` / `UInt`；YaniKo 的 `Long` 是 64 位。`SIZE_T` / 指针宽度对应 `NUInt` / `NInt`。

`InlineArray` 的构造与定位：`InlineArray<Float, 16> { i -> 0f }`（按下标初始化）、`inlineArrayOf(1, 2, 3)`（长度由参数个数决定），或当 `T` 为零值合法类型（见 [3.7](#37-零值初始化zeroed)）时直接写 `InlineArray<Float, 16>()`；`a.size` 是编译期常量，要求 `N >= 1`。作为无对象头的值类型布局原语，用于矩阵、向量或 C 结构体定长字段（大尺寸或运行期定长缓冲应使用 `Array<T>`）。默认 `equals` / `hashCode` 按元素逐个计算，`toString` 输出 `[e0, e1, ...]`。

`Array<T>` 与切片 `Slice<T>` / `MutableSlice<T>`（见 [B6-3](./adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)）：
- **`Array<T>` 的构造**：`Array<T>(size) { i -> ... }`（按下标初始化）、`arrayOf(...)`、`emptyArray<T>()`，或当 `T` 为零值合法类型时直接写 `Array<T>(size)`（`O(1)` 清零分配）；`size < 0` 时 `panic`。不设 `ByteArray` / `IntArray` 等别名，二进制缓冲直接使用 `Array<UByte>`。`==` 与 `hashCode` 按元素顺序逐个计算（比较同一堆对象身份用 `===` / `!==`），`toString` 输出 `[e0, e1, ...]`。`copyInto` / `fill` 均采用“起始偏移 + 元素个数”参数约定（与 `slice(startIndex, size)` 一致）。
- **零拷贝切片**：标准库提供 16 字节值类型 `Slice<T>`（只读窗口）与 `MutableSlice<T>`（读写窗口，额外提供 `s[i] = v` 并可经 `asSlice()` 转为 `Slice<T>`），通过 `arr.asSlice()`、`arr.slice(startIndex, size)`、`arr.asMutableSlice()`、`arr.mutableSlice(startIndex, size)` 等构造（区间不满足 `0 <= startIndex`、`0 <= size` 且 `startIndex + size <= arr.size` 时 `panic`）；`ArrayList<T>` 仅当 `T` 为零值合法类型时开放底层零拷贝切片视图。切片的 `==`、`hashCode` 与 `toString` 同样按窗口内元素内容计算。
- **二进制位转换**：`Float` 提供成员 `toRawBits(): Int` 与静态 `Float.fromBits(bits: Int): Float`；`Double` 提供成员 `toRawBits(): Long` 与静态 `Double.fromBits(bits: Long): Double`。`Array<UByte>`、`Slice<UByte>` 与 `MutableSlice<UByte>` 挂载的浮点大小端读写方法命名为 `readFloat32LE` / `readFloat32BE`、`readFloat64LE` / `readFloat64BE` 与对应 `writeFloat32*` / `writeFloat64*`（按位保真 `-0.0` 与 `NaN` bit pattern）。

`String` 的访问：不支持 `s[i]` 按下标取字符；`for (c in s)` 按 `Char`（Unicode 标量值）逐个解码遍历；按字节只读访问用 `s.bytes`（类型为 `List<UByte>`），与字节数组/切片的 UTF-8 互转用 `s.encodeToUtf8(): Array<UByte>` 与 `Array<UByte>.decodeToUtf8()` / `Slice<UByte>.decodeToUtf8()`。`String` 内建实现 `Comparable<String>` 并支持 `<` / `<=` / `>` / `>=`（按 UTF-8 无符号字节序与长度比较，内部可含 `\0`）。`String + x` 对任意类型的 `x` 成立（调用 `x.toString()` 后拼接，与 Kotlin 一致）；`Int + String` 等左侧不是 `String` 的写法报错。

`Char` 的构造与运算（与 Kotlin 一致）：`Char(code)` 由 `Int` 构造，`code` 小于 0、大于 `0x10FFFF` 或落在代理区 `0xD800..0xDFFF` 时 `panic`；`c + n` / `c - n`（`n: Int`）得 `Char`，`c1 - c2` 得 `Int`，可比较大小，可构成区间 `'a'..'z'` / `'a'..<'z'`；运算结果不是合法 Unicode 标量值时 `panic`。

`String` 的内容始终是合法 UTF-8：由原生代码（如 `@Native` 返回值）创建 `String` 时，非法字节序列在创建时替换为 `U+FFFD`，之后的遍历不会遇到非法序列。`String` 可以包含 `\0`，原生代码应按长度而不是 `\0` 判断结尾。

### 3.2 数值语义

- **无隐式转换**：不同数值类型之间一律显式转换：`.toByte()` `.toShort()` `.toInt()` `.toLong()` `.toUByte()` `.toUShort()` `.toUInt()` `.toULong()` `.toNInt()` `.toNUInt()` `.toFloat()` `.toDouble()`。
  - 整数转整数：按二进制补码截断/扩展。
  - 浮点转整数：向零取整后**饱和**到目标范围，`NaN` 得 0。
  - 整数转浮点：就近舍入。
- **溢出**：整数 `+ - *` 一律二进制补码回绕，不报错。
- **窄整数运算各自封闭**：`Byte` / `Short` / `UByte` / `UShort` 的算术与位运算结果仍是本类型，按本类型位宽回绕（`Byte + Byte -> Byte`）；不同整数类型之间不能直接运算，必须先显式转换。这与 Kotlin（升格为 `Int`）不同。
- **除法**：整数 `/` 向零取整，`%` 的符号跟随被除数。除数为 0 时 `panic`。`MIN_VALUE / -1` 结果为 `MIN_VALUE`，`MIN_VALUE % -1` 为 0。
- **位运算**：与 Kotlin 一样用中缀函数 `a and b`、`a or b`、`a xor b`、`a shl n`、`a shr n`、`a ushr n` 和方法 `a.inv()`，对所有整数类型内建；三个移位函数的右操作数一律为 `Int`（如 `1uL shl 40`）。移位位数按位宽取模（如 `Int` 取低 5 位）；`shr` 对有符号数为算术右移、对无符号数为逻辑右移，`ushr` 总是逻辑右移。
- **浮点**：直接使用 `<` / `<=` / `>` / `>=` / `==` / `!=` 运算符时遵循 IEEE 754（除以 0 得无穷或 `NaN`，不 `panic`，`-0.0 == 0.0`，`NaN` 比较均为 `false`）。所有数值类型与 `Char` 内建实现 `Comparable<Self>` 及 `operator fun compareTo(other: Self): Int`；其中 `Float.compareTo` 与 `Double.compareTo`（含经 `Comparable<T>` 分派与 `sort()`）采用 IEEE 全序（`-0.0 < +0.0`、`NaN` 在最大端且 `NaN.compareTo(NaN) == 0`）。
- **转字符串**：整数按十进制输出；浮点输出能精确还原原值的最短十进制表示，且总带小数部分（`1.0`、`0.0`、`-2.5`，不写成 `1`、`.0`），绝对值不在 `[1e-3, 1e7)` 内时用科学计数形式（如 `1.0E10`、`1.5E-4`），特殊值为 `NaN`、`Infinity`、`-Infinity`（与 Kotlin 一致）。 `-0.0` 输出 `-0.0`（`-0.0 == 0.0` 仍为 `true`）。

### 3.3 可空类型

- `T?` 表示可能为 `null`。引用类型的 `T?` 就是可空指针；值类型的 `T?` 布局为 `{ T value; Boolean has }`（`Unit?` 只含 `Boolean has`）。
- 嵌套可空合并：`T??` 等同 `T?`，泛型参数本身可空时也一样。
- `Nothing?` 是无期望类型时 `null` 字面量的类型，为所有 `T?` 的子类型；但 `Nothing?` 只参与类型推导，不得落地为变量、字段、参数、返回值或泛型实参的实际类型（如 `val x = null`、`arrayListOf(null)` 编译报错，须显式标注具体可空类型），且不满足 `AnyRef` / `AnyValue` 约束（见 [B4-3](./adr/batch4/3：Nothing可空不落地与双宇宙约束归属.md)）。`Unit?` 为合法可空值类型（如对返回 `Unit` 的方法做安全调用 `obj?.voidMethod()` 的结果）。
- 对非空类型 `T` 的值使用 `?.`、`?:`、`!!` 与 Kotlin 一致允许通过；后缀 `?` 只作用于 `T?` 与 `Result<T, E>`，用于非可空非 `Result` 类型时编译报错。
- `?.`、`?:`、`!!`、后缀 `?` 的含义见 [7.1](#71-可空与-result-的统一运算)。
- 值类型可空左值上的安全调用：`var s: Vec2?` 时 `s?.scale(2f)`（`mutating fun`）展开为“非空则取出、修改并写回”；接收者不是可写左值时编译报错。
- **智能转换**：在 `if (x != null)`、`x is T`、`when` 分支等判定之后自动收窄类型。适用于：局部 `val`、函数参数、本模块内无自定义 `get()` 的 `val` 属性，以及在判定与使用之间未被修改、且未被会修改它的 Lambda 捕获的局部 `var`（与 Kotlin 规则一致）。

### 3.4 内存布局

- `struct`、`InlineArray` 按字段声明顺序和 MSVC C11 自然对齐排列，可用 `@Align(N)` 提高 `struct` 或存储字段（`struct` / `class` / `object` / `companion` 字段及顶层变量）的对齐；无字段的空 `struct` 占 1 字节。`@Align` 与 GC 堆正交，高对齐值类型可直接作为 `class` 字段、顶层变量或被闭包捕获装箱。
- 无负载 `enum` 为 `Int`；带负载 `enum` 为 `{ UInt tag; union { 各变体字段 } }`。
- 引用类型（`class`、`String`、闭包、集合等）在字段与变量中都是一个 8 字节指针。
- GC 不移动对象。原生代码在一次调用之外还持有对象指针时，必须调用 `yk_root_add` 登记（见 [B1-2](./adr/batch1/2：值类型与ShadowStack精确GC.md)）。

### 3.5 泛型

- `class Holder<T>(val v: T)`、`fun <T : Comparable<T>> max(a: T, b: T): T`，多个约束写 `where T : A, T : B`。
- 没有型变（见 [B1-3](./adr/batch1/3：全单态化真泛型且无型变.md)）。值类型实参按具体类型生成专用代码，引用类型实参在绑定等价时共用代码。为不同重载或分派生成不同代码不改变对象的具体类型。泛型函数内可直接使用 `x is T` 和 `x as T`，无须 `reified`。见 [B10-1](./adr/batch10/1：具体类型身份与共享表示.md)。
- 同一泛型接口不能以不同类型实参多次实现（含经父接口间接实现），如 `class A : Comparable<A>, Comparable<B>` 编译报错。
- 只有 `InlineArray` 接受整数常量作类型参数，用户泛型的参数只能是类型。
- 两个内建约束：`T : AnyRef`（T 为引用类型）、`T : AnyValue`（T 为值类型）。
- 具体泛型类型在运行时保留全部实参，逐层区分嵌套类型和可空性。`ArrayList<String>`、`ArrayList<String?>` 与 `ArrayList<Item>` 即使为空也具有不同的类型。将对象赋给 `AnyRef`、接口或可空变量不改变该对象的实际类型。
- 对完整指定的泛型目标，`is`、`!is`、`as`、`as?` 可直接核验具体实参，无须从源表达式的静态类型推出。若 `x: AnyRef` 实际持有 `ArrayList<String>`，则 `x is ArrayList<String>` 和 `x is List<String>` 成立，`x is ArrayList<String?>` 不成立，`x as? ArrayList<Item>` 返回 `null`。静态可证明不相干的类型仍按原规则报错。
- 函数类型出现在实参或签名中时，区分接收者、参数、返回类型、各层可空性与挂起能力。保留函数类型不能直接用作类型判定或转换目标的规则。`suspend` 的开放范围仍按 §7.4。本次不增加反射接口、型变或星投影。

- `Nothing` 没有正常值，满足任意泛型约束。允许它作为泛型实参，`Result<Nothing, String>` 可以持有 `Err`，`Deferred<Nothing>` 可以失败或取消。它与 `Unit` 身份不同，不能通过零值初始化产生。原有数组元素限制和 §3.3 的 `Nothing?` 限制不变。见 [B14-3](./adr/batch14/3：底类型与泛型存储.md)。

### 3.6 AnyRef、AnyValue 与装箱

- **`AnyRef`**：所有引用类型（`class`、`object`、`String`、闭包、集合、匿名对象）的公共父类型，可作变量与参数类型，`AnyRef?` 可为 `null`。值类型**不是** `AnyRef`：`val a: AnyRef = 1` 编译报错。
- **`AnyValue`**：只能用作泛型约束，表示值类型（基础类型（含 `Unit`）、`struct`、`enum`、`InlineArray` 及其可空形式），不能作变量或参数类型。
- **装箱一律显式**：`Boxed<T : AnyValue>` 是标准库普通类，`val a: AnyRef = Boxed(1)`；`a is Boxed<Int>` 可准确判断（值类型实参不擦除），之后通过 `a.value` 取值。`Boxed` 的 `equals` / `hashCode` / `toString` 转交给内部值。
- **`toAny()`**：编译器内建 `fun <T> T.toAny(): AnyRef`，值类型装箱（返回 `Boxed<T>`）、引用类型原样返回，供泛型代码使用。
- **每个类型都有** `toString()`、`hashCode()`、`equals()`，与是否为 `AnyRef` 无关：class 默认按引用身份；struct 与 `enum` 默认逐字段（含变体标签）。因此任何类型都能用 `==`、放进字符串模板、作 `HashMap` 的键。
- 与 Kotlin 的区别：Kotlin 的 `<T : Any>` 表示“非空”，YaniKo 的 `<T : AnyRef>` 表示“引用类型”。`listOf(1, "a")` 不能编译，需写 `listOf<AnyRef>(Boxed(1), "a")`。取舍见 [B1-10](./adr/batch1/10：类型体系与无继承无反射.md)、[B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)。

### 3.7 零值初始化（`zeroed`）

满足下列条件之一的类型称为**零值合法类型**（全 0 字节在运行时即为合法值，不破坏空安全或类型封装，见 [B6-3](./adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)）：

- 所有数值类型（零值为 `0` / `0u` / `0.0`）、`Boolean`（`false`）、`Char`（`'\u0000'`）、`Unit`；
- 任意可空类型 `T?`（零值为 `null`）；
- 元素类型 `T` 为零值合法类型的 `InlineArray<T, N>`；
- 所有存储字段的类型递归均为零值合法类型、无 `init` 块、无字段默认初值表达式（含主构造存储字段的 `= expr` 默认参数与体内字段初值），且调用处对所有存储字段及主构造器（无非公开构造器拦截，即不绕过 `private` / 不可见构造器封装）均拥有合法访问权限的 `struct`。

非空引用类型（`String`、`class`、`Array`、接口、闭包）、`enum` 及不满足上述条件的 `struct` 均**不是**零值合法类型。

标准库提供内建 `fun <T> zeroed(): T`，返回全零初始化的 `T` 值（如 `var msg = zeroed<MSG>()`）；`T` 不是零值合法类型（或在未约束泛型参数上调用）时编译报错。`Array<T>(size)` 与 `InlineArray<T, N>()` 的无初始化器重载遵循同一判定规则。

## 4. 声明

### 4.1 变量与常量

- `val` 不可重新赋值，`var` 可以。局部变量可省略类型（由初始值推断）。
- `const val MAX_SIZE = 42`：编译期常量，只能放在顶层、`object` 或 `companion` 里，类型限于基础类型和 `String`。
- `lateinit var view: View`：只能用于非空引用类型的 `var`（`class` 属性、顶层或局部；不能用于 `struct` 字段），初始化前读取 `panic("lateinit property 'view' has not been initialized")`。
- 顶层 `@Native("name") val FOO: T`：声明由宿主在模块装载时按空间一次性注入的只读顶层值（值类型按值复制，引用类型保存同一空间内的对象引用并维持引用身份）。不支持 `@Native var`，且不得附带 `= expr` 初始化表达式、`const`、`lateinit` 或属性委托 `by`（见 [B8-4](./adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)）。
- **顶层初始化**：空间装载模块时，先完成全部静态契约与宿主绑定校验，再按模块内文件路径字典序、文件内声明顺序物化全部 `@Native val`，随后按同一顺序执行普通顶层 `val` / `var` 初始化（每个空间各一份）。
  直接或间接读取本模块尚未物化的 `@Native val` 或尚未初始化的普通顶层变量（含循环初始化），一律触发 `panic`。已装载完毕的依赖模块及编译期 `const val` 不受此限。
- **装载失败**：若因 `panic` 回滚，模块视为未装载。此次装载的代码永久失去执行资格，重装同名模块也不能恢复。对已逃逸至其他模块或宿主的对象与闭包，按以下规则处理（见 [B8-9](./adr/batch8/9：装载实例身份与退役版本回收.md)）：
  - 若对象的类声明在此次装载的模块中，调用该对象的成员一律 `panic`，与是否访问模块状态无关。自定义属性访问器、`inline` 成员、接口与基础方法分派、宿主调用都不例外。调用此次装载的模块代码创建的闭包（Lambda、函数引用与对象表达式）同样 `panic`。
  - 对象的名义类型与身份不变。`is` / `as`、`===` 及类未覆盖的默认 `equals` / `hashCode` / `toString` 不受影响。`data class` 自动生成的 `equals` / `hashCode` / `toString` / `copy` / `componentN` 属于该类的成员，同样 `panic`。已成功构造的对象仍可按原有规则直接读写字段（含没有自定义访问器的属性）；构造本身失败见 §4.4。
  - 顶层函数与扩展函数按自身所属模块执行。把这类对象作为参数或扩展接收者传入不会导致 `panic`，但函数体对它的操作仍受上述限制。

### 4.2 函数

```kotlin
fun add(a: Int, b: Int = 1): Int {
    return a + b
}
fun twice(x: Int) = x * 2
inline fun <T> T.also(block: (T) -> Unit): T { block(this); return this }
```

- 块体函数省略返回类型时为 `Unit`；表达式体函数可推断返回类型，但 `public` 函数必须显式写出（`Unit` 除外）。
- 默认表达式在提供它的声明处解析名称，可引用前序参数和合法接收者。继承的默认实参按 [§4.5](#45-interface) 确定来源。
- 调用时先求值显式接收者，再按书写顺序求值显式实参（包括具名实参），最后按形参声明顺序补齐缺省实参，随后进入函数体。每个用到的默认表达式在调用点按本次调用的逻辑类型实参求值一次，显式传值时不求值对应的默认表达式。
- 支持按参数类型重载。直接调用时，先在适用的同名非泛型声明中决议。全部不匹配时才考虑泛型声明。多个适用的非泛型重载无法消除歧义时编译报错，默认参数导致的歧义同样报错。选定声明后再检查挂起上下文，不因缺少挂起能力改选其他重载。
- 当 `f` 同时是可见函数名和一个靠扩展 `operator fun invoke` 才能调用的值时，`f(...)` 优先选择适用的同名函数，全部不匹配才尝试扩展 `invoke`。要直接调用扩展可写 `f.invoke(...)`。函数值和自带成员 `invoke` 的值仍按原有规则决议。
- **字面量参与重载**：实参是无后缀字面量且多个重载都能接受时，按 Kotlin 规则优先选默认类型：整数优先 `Int`，其次 `Long`；浮点优先 `Double`。例如同时有 `f(x: Byte)` 与 `f(x: Int)` 时，`f(1)` 选 `f(x: Int)`。
- 具名参数必须写在所有位置参数之后。
- 允许局部函数（等同于闭包）。
- 函数参数不可重新赋值；`struct` 参数按值传入，函数内不能修改，也不能对它调用 `mutating fun`。
- **`vararg`**　`fun sum(vararg xs: Int): Int` 在函数内把 `xs` 视为 `List<Int>`。每个函数最多一个变长参数，只能放在末尾或紧接尾随函数形参之前。直接调用时，以定长 `Array<T>` 新建参数列表。可用 `*xs` 展开已有 `List<T>`（含 `Array<T>`）、`Slice<T>` 或 `MutableSlice<T>`。
  - 局部函数、成员、扩展和接口方法均遵守这项规则，同步和挂起一致。取得函数引用后，按函数类型传入一份 `List<T>`。
  - 接口重写必须保留 `vararg` 的位置和元素类型。继承、默认实现和委托转发都保留这项要求。`vararg xs: T` 与普通形参 `xs: List<T>` 不能互相实现。
- **`infix fun`**：`infix fun Vec2.dot(o: Vec2): Float`，可写成 `a dot b`。必须是成员函数或扩展函数，恰好一个参数，不能带默认值，也不能是 `vararg`。
- **`inline fun`**：
  - 调用处展开函数体；函数类型参数传入的 Lambda 也一并展开，不创建闭包。
  - `noinline` 标记的函数类型参数不展开，照常作为闭包传入；`crossinline` 标记的 Lambda 会展开，但不允许非局部返回（用于被转交给其他闭包执行的场合）。
  - 内联函数不能直接或间接递归。
  - `public inline` 函数的函数体只能使用 `public` 声明，或标了 `@PublishedApi` 的 `internal` 声明。
  - 启用编译器插件时，展开发生在插件执行之后（见 §4.9）。
- 模块至多有一个入口。根命名空间的无参顶层 `fun main()` 或 `fun main(): Int` 都可加 `suspend`。正常返回时 `Unit` 的退出码为 0，`Int` 的返回值即退出码。装载模块时不自动执行，由宿主决定是否调用。

### 4.3 `struct`（值类型）

```kotlin
struct Vec2(var x: Float, var y: Float) {
    fun length(): Float = sqrt(x * x + y * y)
    mutating fun scale(k: Float) {
        x *= k
        y *= k
    }
}
```

- 主构造函数、`init { }` 块与次构造函数 `constructor(...) : this(...)` 的规则同 `class`；赋值、传参、返回都是整体拷贝。
- **可变性**：绑定在 `val` 上的 struct 整体不可变，不能给字段赋值，也不能调用 `mutating fun`；`val` 字段在任何情况下都不能重新赋值。不可变只到值本身为止：struct 里引用类型字段指向的对象仍可按其自身规则修改。
- **`mutating fun`**：方法默认不能修改 `this`；要修改自身字段必须标 `mutating fun`，且只能在可写左值上调用。扩展函数同理：`mutating fun Vec2.reset()`。
- **可写左值与“取出-修改-写回”**：
  - 直接可写：局部 `var`、`mutating fun` 中的 `this`、可写左值的 `var` 字段、任意 class 引用的 `var` 字段、可写左值 `InlineArray` 的元素 `a[i]`。
  - 带 `set` 的下标与属性：`list[i].x = 1`、`list[i].scale(2f)`、`obj.pos.x = 1`（`pos` 是带自定义访问器的 `var` 属性）一律展开为“取出副本 → 修改 → 写回”，即 `val t = list[i]; t.x = 1; list[i] = t`。因此对 `Array`、`MutableSlice`、`MutableList`、`MutableMap` 及用户类型都成立，效果等同原地修改。
  - `struct` 上自定义的 `var` 属性访问器中，`set(value)` 隐式具有 `mutating` 语义（可修改 `field` 或 `this` 的可变字段，且只能在可写左值上赋值）；`get()` 不带 `mutating`，不能修改字段。不额外设置 `mutating set` 语法。
  - 接收者路径从左到右求值，先选定容器，再求值对应的下标。后续改写引用变量不会改变已选定的对象。写回沿用原下标和取出的副本，不重复调用 getter。直接可写的嵌套字段只更新该字段，保留同时改动的兄弟字段。
  - 没有 `set` 的来源（普通函数返回值、只读下标、只读属性）是临时副本，对其赋字段或调用 `mutating fun`（如 `make().x = 1`）编译报错。`for (v in list)` 中的 `v` 是不可变副本。
- **接口**：struct 可声明实现接口，但这些接口只能用作泛型约束；把 struct 值赋给接口类型的变量或参数，编译报错。struct 不能实现 `sealed interface` 或 `fun interface`。
- **默认成员**：`equals` / `hashCode` / `toString` 覆盖**所有存储字段**（主构造中的 `val` / `var` 与类型体内声明的带幕后字段属性），按声明顺序逐个处理；`equals` 用各字段的 `==`（浮点字段遵循 IEEE，`NaN != NaN`）；`toString` 格式为 `Vec2(x=1.0, y=2.0)`，字符串字段不加引号（见 [3.6](#36-anyrefanyvalue-与装箱)）。可自行声明 `fun equals(other: Vec2): Boolean` 等覆盖。
- `data struct`：额外生成 `copy` 与 `componentN`，二者只针对主构造参数，且主构造参数必须都是 `val` / `var`。
- 允许无字段的空 `struct`（布局上占 1 字节）。不支持类委托 `by` 与成员属性委托 `by`（`struct` 本身可作为委托对象供 `class` / `object` / 顶层 / 局部变量使用）；递归包含自身的 struct 编译报错。

### 4.4 `class`（引用类型）

```kotlin
class Counter(val name: String, start: Int = 0) : Clickable, Logger by ConsoleLogger() {
    var count = start
        private set
    val label: String get() = "$name: $count"
    init { println("created $name") }
    constructor(name: String, config: Config) : this(name, config.start)
    override fun click() { count++ }
}
```

- 所有类都是 final，不能继承类。可实现多个接口，也可用 `by` 把某个接口的实现委托给一个对象。委托表达式可引用主构造参数，包括声明为 `val` 或 `var` 的参数，此时不能访问 `this`。
- 有主构造函数时，次构造函数必须直接或间接委托给它（`: this(...)`）。属性初始化和 `init` 块按声明顺序执行，然后执行次构造函数体。
- **构造失败**：构造期间允许 `this` 逃逸。只有本次调用的构造函数（含委托构造、属性初始化、`init` 块及次构造函数体）全部正常结束，才算构造成功。
  若 `panic` 回卷出尚未完成的构造调用，已逃逸的对象仍可用 `===` 比较身份、用 `is` / `as` 判定或转换类型，类未覆盖的默认 `equals` / `hashCode` / `toString`（按引用身份）也照常可用；但此后读写其字段或调用其成员一律 `panic`，即使该字段已经赋值、所属模块仍然有效也是如此。
  构造成功后才发生的模块初始化失败不算构造失败，按 §4.1 处理（见 [B8-13](./adr/batch8/13：构造失败与对象逃逸.md)）。
- 属性可自定义 `get()` / `set(value)`，访问器中用 `field` 访问幕后字段；getter 的可见性与属性一致，setter 默认继承属性可见性，显式标注只允许相同或更窄。读取须能访问属性，赋值还须能访问 setter。复合赋值和每一级实际发生的值类型写回都要核对相应读写权限。修改引用所指对象的成员无需写回引用属性。见 [B14-2](./adr/batch14/2：属性与访问器的访问资格.md)。
- 显式实现接口成员必须写 `override`。成员重写、可见性下限与默认实参继承见 [§4.5](#45-interface)。
- 可嵌套声明类型（只作命名作用域，没有 `inner`）。
- **相等**：未定义 `equals` 时，`==` 等同 `===`（引用相等），默认 `toString()` 为 `类名@身份哈希`（身份哈希的小写十六进制，与 Kotlin 一致；不是对象地址，同一程序在解释与 AOT 下输出一致）。局部类沿用其自身类名（`Foo@<hex>`）；匿名对象一律输出 `<anonymous>@<hex>`；`companion` 输出 `Outer.Companion@<hex>`。自定义相等写 `fun equals(other: Foo): Boolean`（参数为本类型，不写 `override`）；静态类型为 `AnyRef` 或接口时按运行期类型分派：类型不同为 `false`，相同则调用该类型的 `equals`。若泛型实例的 `equals` 或 `hashCode` 依赖不兼容的具体实参绑定，经接口或 `AnyRef` 比较时双方均返回 `false`，不调用不兼容的实现。无关方法的特化不影响相等性。相等对象须有相同哈希码，`hashCode` 同理。`===` / `!==` 只能用于引用类型。当 `==` / `===` 两侧静态上可证明不可能为同一对象时（两个不同的具体 `class`，或一个具体 `class` 与一个它未实现的 `interface`）编译报错；至少一侧为 `AnyRef` 或该类实现的接口时允许编译并走运行期比较。
- `data class`：自动生成按主构造参数比较的 `equals`、`hashCode`、`toString`（格式同 `struct`：`Foo(a=1, b=2)`），以及 `copy`、`componentN`。主构造至少有一个参数且必须**全部**标为 `val` / `var`；不允许手写 `copy` 或 `componentN`（编译报错）；可手写 `equals` / `hashCode` / `toString` 覆盖自动生成实现。

### 4.5 `interface`

```kotlin
interface Shape : Named {
    val area: Double
    fun describe(): String = "$name: $area"
}
sealed interface UiEvent
data class Click(val x: Int, val y: Int) : UiEvent
object Close : UiEvent
fun interface OnClick { fun invoke(x: Int, y: Int) }
```

- 可声明抽象属性和方法，也可带默认实现；接口可继承接口；接口不能有状态字段。
- **`sealed interface`**：直接子接口和直接实现者须在同一模块内声明，具体实现者限 `class` / `data class` / `object`。`when` 对其做穷尽检查。
- **`fun interface`**：只有一个抽象方法的接口。期望类型为 `fun interface` 时，可直接传 Lambda（`val h: OnClick = { x, y -> ... }`）。

#### 方法重写与合并

以下规则适用于子接口重写、多父接口合并同一方法、类型实现接口、继承默认实现和 `by` 委托转发，普通方法和挂起方法一致。

- 代入类型实参后，同一方法的逻辑返回类型必须完全一致，包括可空性、泛型实参和嵌套函数类型。不能只靠返回类型区分重载，也不允许重写时收窄返回类型。挂起能力必须相同，`vararg` 须符合 [§4.2](#42-函数)。见 [B12-1](./adr/batch12/1：接口方法重写的返回类型.md)。
- 重写接口成员时，方法、属性与 setter 的可见性均不得窄于所重写的声明，允许放宽（`private` < `internal` < `public`）。三者分别检查。将接口的 `val` 重写为 `var` 时，新增的 setter 可自行限制可见性。
- 多接口继承同一成员时，重写声明、继承的默认实现和 `by` 委托转发须满足所有父声明的访问要求，与父接口顺序无关。`internal` 按声明模块判断，另一模块的 `internal` 不能替代它。委托不改变原成员的访问范围。该规则同样适用于子接口重写与泛型实例化。见 [B14-6](./adr/batch14/6：接口重写的可见性下限.md)。
- 不兼容的重写或合并在该声明处即为编译错误。例如 `Reader<T>` 声明了 `fun read(): T`，继承 `Reader<Int>` 的子接口就不能重写成 `fun read(): String`，即使还没有实现类或调用者。

#### 默认实参继承

重写方法继承默认实参。任何重写声明都不得写默认值，包括给原本必填的参数添加默认值，或重复原声明的值。通过接口、实现类型或委托类型调用时，均按以下规则确定每个形参的默认值。见 [B12-2](./adr/batch12/2：接口方法默认实参的继承.md)。

- 按形参位置追溯提供默认表达式的原始声明。经多条继承路径到达同一声明只算一次。没有来源时，该位置没有默认值。只有一个来源时，继承该表达式。
- 同一位置有多个独立来源时，在合并方法的声明处报编译错误，即使表达式相同或另写了重写方法体。父接口的排列顺序不影响结果。
- 不同位置可以分别继承。默认表达式引用的前序形参按原声明中的位置取得本次调用的值，重写中的形参名不影响绑定。

```kotlin
interface Left { fun sum(x: Int = 10, y: Int): Int }
interface Right { fun sum(x: Int, y: Int = 20): Int }

class Both : Left, Right {
    override fun sum(x: Int, y: Int): Int = x + y
}

fun example(): Int = Both().sum() // 30
```

上例中，静态类型为 `Left` 的接收者仍须传入 `y`，静态类型为 `Right` 的接收者仍须传入 `x`。只有能看到合并后声明的调用方才可同时省略两者。

### 4.6 `object`、`companion` 与对象表达式

- `object Config : Loader { ... }`：单例，每个空间一个实例，在该空间首次访问前初始化。初始化过程中 `panic` 后，此单例在该空间内永久失败，之后每次访问都 `panic`；初始化期间（直接或间接）再次访问自身时 `panic`（循环初始化）。`companion` 同理。
- `companion { ... }` 或 `companion : Factory<Foo> { ... }`：可写在 `class`、`struct`、`interface`、`enum` 体内，成员通过外围类型名访问（`Foo.create()`），在外围类型自身内部也可直接省略类型名访问（同名局部变量或实例成员优先，与 Kotlin 一致），每个类型最多一个。需要把伴生对象本身作为值传递时，直接将外围类型名 `Foo` 用在值表达式位置即可（不另外引入 `Foo.Companion` 隐式成员名；没有 `companion` 的类型名写在值位置时编译报错）。
- **对象表达式**：`val l = object : Listener, Closeable { override fun onClick() { ... } ... }`，现场创建一个实现接口的匿名对象（引用类型）。表达式的类型是它实现的接口（实现多个时，以期望类型为准）。可捕获外层变量，规则同 Lambda。
- **无父类型的匿名对象**：`val p = object { val x = 1; val y = 2 }`，隐式父类型为 `AnyRef`。具体类型（能访问 `p.x`）只在局部变量与 `private` 声明中保留；经非 `private` 的函数或属性传出时退化为 `AnyRef`。

### 4.7 `enum`（值类型联合）

```kotlin
enum Color { Red, Green, Blue }

enum Result<T, E> {
    Ok(value: T),
    Err(error: E);

    fun isOk(): Boolean = this is Ok
}
```

- 变体用逗号分隔；如果还有成员，在最后一个变体后写 `;`。变体名用 `PascalCase`。
- 带负载变体的字段只读，且字段名不能为 `name` 或 `ordinal`（与内建成员冲突时编译报错）。`enum` 不能声明存储属性、`init` 块、主构造函数或 `mutating fun`，但可声明普通方法、无幕后字段的计算属性（`get()`）、`companion`、嵌套类型，也可像 `struct` 一样实现接口（仅作泛型约束，不可赋给接口变量）与自定义 `equals` / `hashCode` / `toString`。
- 变体名（如 `Ok`、`Result.Ok`）**不是独立类型**，不能作变量/参数类型标注或 `as` / `as?` 的目标。
- **构造**：`Color.Red`、`Result.Ok(1)`。期望类型已知时（赋值、返回、传参、`when` 分支）可省略枚举名，写 `Red`、`Ok(1)`；此时同名的变体优先于其他同名符号。
- **判别与取值**：`x is Ok`（或 `x !is Ok`），或在 `when (x)` 分支中写 `Ok -> ...` / `is Ok -> ...`（无负载变体同样支持 `Red ->` 与 `is Red ->`）；之后 `x` 智能转换为该变体，可直接访问 `x.value`。不支持 `Ok(v) ->` 解构模式。
- **相等**：默认按变体标签和负载逐字段比较（见 [3.6](#36-anyrefanyvalue-与装箱)）。
- **默认 `toString` 与内建成员**：无负载变体输出变体名（`Red`），带负载变体按 data 格式输出（`Ok(value=1)`）。每个变体自带 `name: String`（变体名）与 `ordinal: Int`（声明序号，从 0 开始）；`entries` 由标准库在集合类型就位后提供。
- 直接或间接递归包含自身的 `enum` 编译报错，需要递归结构时改用 `sealed interface` + `class`。

### 4.8 其他声明

- **局部类型**：函数体内可声明 `class` / `data class` / `struct` / `data struct` / `enum` / `interface`，只在所在块内可见；局部类可捕获外层变量，规则同 Lambda。
- **解构声明**：`val (a, b) = expr`、`for ((k, v) in map)`、Lambda 参数 `{ (k, v) -> ... }`。按位置依次调用 `component1()`、`component2()`……；用 `_` 跳过不需要的位置。
- `typealias Handler = (Int) -> Unit`，可带泛型参数。
- `annotation class Arrangable(val key: String = "")`：参数类型限于基础类型、`String`、无负载 `enum`。用户注解类与普通类型共用声明名称空间，遵守 §8 的导入、别名及可见性规则。注解可用于函数、类型、属性、参数，原样保留给编译器插件（见 [B1-5](./adr/batch1/5：开放Typed-HIR编译器插件接口.md)）。

### 4.9 编译器插件与隐藏参数（M5）

- 泛型模板中，依赖类型实参的调用可以保留候选声明，结果类型也可以依赖实参。插件可查询候选、依赖结果类型及待诊断状态，不得把待定结果当作已确定类型使用。实例化时重新决议，所有可执行实例都必须完成类型检查。仅因插件读取模板，不提前报告原本在实例化时才报告的错误。
- 插件按声明顺序处理已完成类型检查的程序。后一个插件看到前一个插件的改写结果。泛型声明上的改写由其实例继承，内联调用展开的是改写后的函数体。
- 插件可为函数添加隐藏参数。源码仍按原声明调用，隐藏参数不能由源码显式指定，不参与重载决议、泛型实参推导或具名参数匹配，也不改变源码看到的函数类型。
- 例如，给 `Greeting(name: String)` 添加隐藏上下文后，源码仍写 `Greeting("Alice")`。直接调用、递归调用与跨模块调用都须能按插件规则取得所需上下文，否则编译报错。
- 原本合法的函数引用仍按原函数类型使用，创建引用时须能绑定所需上下文。接口方法与各实现的隐藏参数要求必须一致。无法绑定或要求不一致时编译报错。
- 改写结果仍须遵守 §8 的可见性与依赖规则。插件不得改变 `@Native` 或 `@External` 声明约定的原生调用签名。

## 5. 表达式与控制流

- **`if`**：`if` / `else` 是表达式（`val m = if (a > b) a else b`），没有三元运算符。
- **`when`**：
  - 有主语时，分支写常量、`in` 区间、`is` 类型或 `enum` 变体；无主语时，分支写布尔条件。主语可绑定变量：`when (val e = poll()) { ... }`。
  - 作为表达式使用时必须穷尽：对 `Boolean`、`enum`、`sealed interface`、可空类型可以靠列全所有情况穷尽，否则必须写 `else`。若 `sealed interface` 在模块内存在非封闭子接口 `OpenSub`，`when` 穷尽检查**不**自动放行，必须写 `else` 或显式覆盖 `is OpenSub` 及全部其余分支；匹配中间 `sealed` 子接口 `is SealedSub` 视为覆盖其传递包含的全部具体子类型。
  - 密封层次按声明判断，与实例化顺序无关。按被匹配类型的实参排除不可能的子类型。若 `Message<T> : Event<T>`，对 `Event<Int>` 可用 `is Message<Int>` 覆盖这一支。若 `Message<T> : Event`，列出若干特化不能覆盖整支。有未确定的参数、隐藏分支或无法证明穷尽时，须匹配覆盖整支的类型或写 `else`。见 [B14-1](./adr/batch14/1：密封接口的声明关系与穷尽性.md)。
- **循环**：
  - `while (cond) { }`、`do { } while (cond)`。
  - `for (x in expr) { }`，`expr` 可以是区间、`InlineArray`、`Array`、`Slice`、`MutableSlice`，或提供 `operator fun iterator()` 的类型。迭代器需提供 `operator fun hasNext(): Boolean` 与 `operator fun next(): T`；迭代器是 struct 时，`next` 为 `mutating`。
  - 标签：`outer@ for (...) { ... break@outer }`；`break` / `continue` 不带标签时作用于最内层循环。
- **区间**：`a..b` 为闭区间，`a..<b` 为半开区间；标准库提供中缀函数 `until`（同 `..<`）、`downTo`、`step`，如 `for (i in 10 downTo 0 step 2)`。
- **自增自减**：`i++`、`i--`（也可写 `++i`、`--i`，含义相同）等价于 `i += 1` / `i -= 1`，可用于任何可写左值（如 `list[i].count++`）。**只能作语句**，不能出现在表达式中（`val a = i++` 编译报错）。自定义类型通过 `operator fun inc()` / `dec()` 支持。
- **类型判定**：`is` / `!is`；`as` 转换失败 `panic("cannot cast 'X' to 'Y'")`（运行期源值为 `null` 时 `X` 为 `null`），`as?` 失败得 `null`（`null as Y?` 与 `null as? Y` 合法并返回 `null`）。两侧静态上可证明不相干时编译报错（与 `==` / `===` 规则一致），如具体 `class` 与它未实现的接口、`AnyRef` 与值类型（值类型需经 `Boxed`）；若 `sealed interface` 存在非封闭子接口则静态放行，仅当其封闭实现集全为已知具体类/`object` 且与目标无交集时报错；静态已知成立的冗余 `is` / `as` / `as?` 允许通过。函数类型不能作 `is` / `!is` / `as` / `as?` 的目标（含 `when` 的 `is` 分支），需要运行期判断时改用 `fun interface`（理由见 [B3-5](./adr/batch3/5：泛型值类型特化与引用类型共享.md)）。
- **`in` / `!in`**：调用 `contains`。
- **求值顺序**：操作数、函数实参、字符串模板中的表达式、复合赋值的左右两侧，一律从左到右求值，每个只求值一次（与 Kotlin 一致）。

### 5.1 运算符与优先级（高到低）

| 优先级 | 运算符 |
| --- | --- |
| 1 | 后缀：`.` `?.` `()` `[]` `!!` `?`（错误传播） |
| 2 | 前缀：`+` `-` `!` |
| 3 | `as` `as?` |
| 4 | `*` `/` `%` |
| 5 | `+` `-` |
| 6 | `..` `..<` |
| 7 | 中缀函数调用（`and` `or` `xor` `shl` `shr` `ushr` `until` `downTo` `step` `to` 及用户 `infix fun`） |
| 8 | `?:` |
| 9 | `in` `!in` `is` `!is` |
| 10 | `<` `>` `<=` `>=` |
| 11 | `==` `!=` `===` `!==` |
| 12 | `&&` |
| 13 | `\|\|` |
| 14 | 语句级：赋值 `=` `+=` `-=` `*=` `/=` `%=`，自增自减 `++` `--` |

- 与 Kotlin 相同，所有中缀函数同一优先级、从左往右结合：`a or b and c` 等价于 `(a or b) and c`，混用时请加括号。中缀调用高于比较：`flags and MASK == 0` 等价于 `(flags and MASK) == 0`。
- 赋值与自增自减是语句，不是表达式。
- `a op= b` 一律等价于 `a = a op b`（`a` 只求值一次），没有 `plusAssign` 一类重载。

### 5.2 运算符重载白名单

只能用 `operator fun` 重载下列名字。重写接口方法和通过 `by` 委托转发时都继承对应的 `operator` 资格，无需重复标记。同步和挂起方法遵循同一规则。接口和实现类都可用 `x()` 调用符合条件的 `invoke`。经多个接口继承同一个签名时，只要其中一个声明具有该资格，合并后的方法也具有。其他同名重载各自判定。位运算是普通中缀函数，自定义类型可直接声明 `infix fun and(...)`。

| 函数 | 对应写法 |
| --- | --- |
| `plus` `minus` `times` `div` `rem` | `+ - * / %` |
| `unaryPlus` `unaryMinus` `not` | `+a` `-a` `!a` |
| `inc` `dec` | `a++` `a--` |
| `compareTo(other): Int` | `< > <= >=` |
| `equals(other): Boolean` | `== !=`（声明时可不写 `operator`） |
| `get` `set` | `a[i]` `a[i] = v` |
| `contains` | `in` `!in` |
| `iterator` `hasNext` `next` | `for (x in a)` |
| `invoke` | `a(args)` |
| `component1` … `componentN` | 解构 |
| `getValue()` / `setValue(v)` | 属性委托 `by` |

属性委托不传宿主对象和属性元数据：`val x by lazy { ... }` 读取时调用 `getValue()`，`var y by state(0)` 写入时调用 `setValue(v)`。局部变量也可使用委托。

## 6. 函数类型与 Lambda

- 函数类型：`(Int, String) -> Boolean`（可带文档参数名如 `(x: Int, y: String) -> Boolean`，仅作注释，不参与类型等价判断）、带接收器 `Scope.() -> Unit`、可空 `((Int) -> Unit)?`；支持 `fn.invoke(...)` 成员调用（含可空安全调用 `cb?.invoke(...)`）。
- Lambda：`{ a, b -> a + b }`；只有一个参数时可省略参数声明，用 `it` 引用；参数可解构 `{ (k, v) -> ... }`。最后一个表达式就是返回值。表达式与语句位置的 `{ ... }` 一律是 Lambda（不作裸作用域块）；尾随 Lambda 的换行规则见 [2. 词法](#2-词法)。
- 尾随 Lambda：最后一个参数是函数类型时可写在括号外，`foo(1) { ... }`，无其他参数时可省略括号。
- **`return`（与 Kotlin 一致）**：
  - 传给 `inline` 函数的 Lambda（未标 `noinline` / `crossinline`）中，裸 `return` 退出外层函数（非局部返回）。
  - 其他 Lambda 中，裸 `return` 编译报错。
  - 任何 Lambda 都可用 `return@label` 只退出 Lambda 自身；隐式标签是接收该 Lambda 的函数名（如 `return@forEach`），也可显式写 `label@ { ... }`。
- **捕获**：按引用共享外层变量（与 Kotlin 一致）。非内联 Lambda 捕获且会修改的 `var` 由编译器放到堆上。循环体内声明的变量与 `for` 循环变量每轮迭代都是新绑定。
- **struct 的 `this`**：`mutating fun` 中的 Lambda、局部函数、局部类或匿名对象捕获 `this` 编译报错；普通方法中捕获的是 `this` 的副本（与 Swift 一致）。
- **函数引用**：`::topLevel`、`::localFun`、`Type::method`（第一个参数为接收者）、`obj::method`（绑定接收者；struct 接收者绑定其副本）、可见 `class` / `struct` 的构造器引用 `::Type` 及带负载 `enum` 变体的构造引用 `Enum::Variant`（期望类型已知时也可写 `::Variant`）；重载与泛型实参由期望类型决定。`mutating fun` 不能被引用。
- **转换为 `fun interface`**：只有 Lambda 字面量与函数引用可在期望类型为 `fun interface` 时自动转换（含 `OnClick { ... }` / `OnClick(::fn)` SAM 构造写法）；函数类型的变量不自动转换。
- **相等与字符串**：闭包（含 SAM 转换结果）是引用类型，一律按引用身份判等（函数引用也不做结构相等），默认 `toString()` 为 `<lambda>@身份哈希`。
- **接收器与 DSL**：
  - 带接收器的 Lambda 内可省略 `this`。嵌套时，内层接收器优先，外层用 `this@Label` 访问；`Label` 是类型名或函数名。
  - 被同一个 `@DslMarker` 注解（`@DslMarker annotation class UiDsl`）标记的接收器类型，在嵌套 Lambda 中不能隐式访问外层的同类接收器，必须写 `this@Outer`。
- **成员扩展**：在类型体内声明的扩展函数同时拥有两个接收器（扩展接收器和所在类型的 `this`），解析时扩展接收器优先。
- 标准库提供 Kotlin 的作用域函数 `let` / `run` / `with` / `apply` / `also` / `takeIf` 与 `repeat`，均为 `inline`，不产生闭包。

## 7. 错误处理与资源

### 7.1 可空与 `Result` 的统一运算

标准库提供 `enum Result<T, E> { Ok(value: T), Err(error: E) }`，编译器把它和可空类型 `T?` 同等对待：`Ok` 对应“有值”，`Err` 对应 `null`。

| 写法 | 对 `T?` | 对 `Result<T, E>` | 是否离开当前表达式 |
| --- | --- | --- | --- |
| `x?.f` 安全调用 | `null` 则得 `null`，否则 `x.f` | `Err` 则原样得到该 `Err`，否则得 `Ok(x.value.f)`；若 `f` 本身返回 `Result<U, E>`，则不再包一层 | 否 |
| `x ?: y` 默认值 | `null` 则取 `y` | `Err` 则取 `y`（`y` 可以是 `return ...` 等 `Nothing` 表达式） | 否 |
| `x!!` 断言 | `null` 则 `panic` | `Err(e)` 则 `panic("unwrap failed on Err: " + e.toString())` | 否 |
| `x?` 传播 | `null` 则当前函数 `return null` | `Err(e)` 则当前函数 `return Err(e)` | 是 |

- **传播的类型要求**：对 `T?` 使用 `x?`，当前函数的返回类型必须是可空类型；对 `Result<T, E>` 使用，当前函数必须返回 `Result<U, E>` 且 `E` **完全相同**，换错误类型显式写 `r.mapErr { ... }?`。
- **Lambda 中的 `x?`**：与裸 `return` 同规则。内联 Lambda 中从外层函数传播（`list.map { parse(it)? }` 遇错直接让外层函数返回 `Err`）；非内联 Lambda 中退出 Lambda 自身（Lambda 返回类型需满足上述要求）。
- **记号**：`?.` 是一个整体记号，`x?.f` 永远是安全调用。要先传播再访问，写 `(x?).f`；或在 `x?` 后换行，下一行以 `.` 开头。
- 智能转换同样适用：`if (r is Ok) r.value`。

### 7.2 `panic`

- **触发**：`panic(msg)`（类型为 `Nothing`）、`!!` 失败、`lateinit` 未初始化、读取尚未就绪的顶层值、违反 §4.1、§4.4 或 §10 的失效访问规则、`InlineArray` / `Array` / 切片或集合越界、整数除以 0、`as` 失败、调用栈溢出。
- **固定文案**（双模逐字一致）：可空 `T?` 的 `!!` 失败为 `null assertion failed`；`Result<T, E>` 的 `!!` 失败为 `unwrap failed on Err: <e>`（`<e>` 为 `error.toString()`）；`as` 失败为 `cannot cast 'X' to 'Y'`（`X` 为运行期类型名，源值为 `null` 时为 `null`；`Y` 为源码中写出的目标类型；泛型实例的运行期类型名中值类型实参照写、引用类型实参写作 `*`，如 `cannot cast 'ArrayList<*>' to 'HashMap<String, Int>'`、`cannot cast 'Boxed<Long>' to 'Boxed<Int>'`）；`lateinit` 未初始化为 `lateinit property 'x' has not been initialized`。
- **行为**：
  1. 打印源码级调用栈，并调用宿主注册的 `panic_hook`。
  2. 回卷到最近一次由宿主通过 `runtime.h` 发起的调用入口，这次调用返回 `YK_ERR_PANIC`。
  3. 回卷路径上只要有外部原生帧（`@Native` / `@External` 调用、原生回调），就改为直接终止进程。
- **栈溢出**：调用深度耗尽运行时限制或宿主线程栈安全余量时触发 `panic("stack overflow")`。最大可递归深度由运行模式、实现与宿主线程栈大小决定，语言层不作保证。
- `panic` 回卷时**不执行** `defer`。
- 语言层不能捕获 `panic`。

### 7.3 `defer` 与 `use`

```kotlin
fun draw() {
    val dc = getDC(hwnd)
    defer { releaseDC(hwnd, dc) }
    ...
}
```

- `defer { ... }` 在所在**块**结束时执行；同一块内的多个 `defer` 按声明的逆序执行。
- 所有正常退出路径都会执行：走到块尾、`return`（含内联 Lambda 的非局部返回）、`break`、`continue`、后缀 `?` 提前返回。写在循环体内的 `defer` 每轮迭代结束时都执行一次。
- **与返回值的先后**：`return expr` 先求出 `expr` 的值，再执行 `defer`，最后返回。例如 `var x = 1; defer { x = 2 }; return x` 返回 `1`。
- **`do-while`**：循环体的作用域延续到 `while (cond)` 求值完毕（与 Kotlin 一致，循环体内的 `val` 在条件中可见），因此循环体内的 `defer` 在每轮条件求值**之后**执行；`continue` 同样先求值条件再执行 `defer`。
- `defer` 块内不能使用 `return`、`break`、`continue` 或后缀 `?` 跳出块外。
- YaniKo 没有析构函数。确定性释放靠 `defer`；标准库在其上提供 Kotlin 的 `inline fun <T : AutoCloseable, R> T.use(block: (T) -> R): R`，因为是泛型约束加内联，struct 也能用且不装箱。

<a id="74-协程与挂起m7-目标语义尚未开放"></a>

### 7.4 协程与挂起

宿主可以按名称启动符合宿主导出条件的公开顶层挂起函数，也可以启动脚本交出的挂起函数值，并在创建任务的线程上驱动、恢复和取消任务。`yani run` 和 `yani-host` 会自动驱动 `suspend fun main` 到结束。同步 `main` 保持原有调用方式，测试入口仍须同步。脚本没有阻塞驱动任务的 `runBlocking`。

```yaniko
fun readCached(): Int = 42

suspend fun load(): Int = readCached()

suspend fun runTask(block: suspend () -> Int): Int = block()

suspend fun example(): Int {
    val task: suspend () -> Int = ::load
    return runTask(task) + runTask { readCached() }
}
```

**函数类型与调用**

- `suspend fun` 声明可能挂起的函数。`suspend (Int) -> String` 表示可能挂起的函数类型。调用的结果仍是声明的返回类型，不自动产生任务句柄。即使实现从未等待，声明的挂起能力仍然有效。
- 普通函数值与挂起函数值严格区分，不双向隐式转换。挂起函数可以直接调用普通函数。传递已有普通函数值时须用 Lambda 显式包装，例如期望 `suspend () -> Int` 时可写 `{ readCached() }`，不能直接传 `::readCached`。
- Lambda 可从期望的挂起函数类型获得挂起上下文。创建或传递挂起函数值本身不会挂起。调用挂起函数或挂起函数值必须处在挂起上下文。普通函数和普通闭包不能仅因外层调用者可挂起就获得此能力。
- 在挂起上下文中，作为普通 `inline` 函数实参且直接展开到该上下文的 Lambda 可以挂起，包括 `use { ... }` 的业务体。此例外不改变参数类型，不适用于 `noinline`、`crossinline`、逃逸或转交普通闭包的代码。不能证明直接展开时拒绝。非局部返回仍按 §6。
- 构造、单例与模块初始化、`defer` 及 `use` 的关闭操作、原生回调等同步边界不能直接挂起，内联不得绕过。上述非法调用均为编译错误。宿主异步操作须先返回，再由调度者恢复脚本。
- 同名同形参的函数不能仅凭声明上的 `suspend` 重载。形参本身是不同函数类型时，按通常的形参类型规则处理。接口方法的重写、合并和默认实参继承见 [§4.5](#45-interface)。
- 没有期望类型的普通 Lambda 不会从函数体反推挂起能力。没有 `suspend` Lambda 字面量语法。直接内联的例外只授权展开点，不改变普通函数值的类型。
- §5.2 中只有 `operator fun invoke` 可以声明为挂起函数。其他隐式调用协议保持同步。只有挂起函数的默认实参可以挂起，省略时按 §4.2 在调用点求值。
- `mutating suspend fun` 只允许能证明直接展开的 `inline` 形式。可变接收者按 §4.3 求值。在所有实参求值成功、进入方法体时登记必要的写回。在求值接收者或实参时取消，不触发该方法的写回。
- 挂起前已成立的智能转换只在绑定稳定时继续有效。参数、局部 `val`、未被捕获且未改写的局部 `var` 与这些稳定根上的不可变存储属性可以保留。被闭包共享的可变绑定需要重新检查。

**借用与原生调用**

- 值和仍由 GC 保活的对象可以跨挂起。对字段、数组或切片的访问保留已选定的所有者和下标。不得把已退出调用的栈地址或宿主临时借用延续到恢复时。
- `@External` 调用本身同步。所有实参求值完成后才为调用准备临时指针。`memScope` 业务体可按直接内联规则挂起，作用域尚未退出时由它固定的缓冲仍然有效。`NInt` / `NUInt` 裸地址本身不能保活对象，外部地址的有效期由提供者保证。见 [B11-1](./adr/batch11/1：跨挂起借用与可变接收者.md)。
- `@Native("name") suspend fun` 由宿主专门的挂起绑定实现，可以同步返回、主动让出、等待定时到期或等待异步完成。原生调用必须先返回，工作线程只投递独立结果。创建任务的线程按声明转换并核验结果，随后继续脚本。普通 `@Native` 与挂起绑定不能互换，签名与实际值遵守 §9。见 [B11-2](./adr/batch11/2：挂起原生函数与宿主契约.md)。

**等待与退出**

- 真正等待才交还执行权。恢复后从挂起点继续，已经完成的求值与副作用不重复。挂起不退出作用域，不执行 `defer`。同一空间中的其他任务可在此期间修改共享状态。
- 协程只在创建线程恢复。完成通知本身不进入脚本。取消采用协作方式，不抢占正在执行的普通代码。在让出、等待及恢复消费前检查取消，纯计算循环没有隐式取消点。恢复消费结果之前若同时观察到取消和完成，取消优先。
- 任务在取消点观察到取消后结束，不执行后续业务代码。由内向外退出活动作用域，按登记逆序各执行一次仍待执行的 `defer`，包括 `use` 的关闭。保留内联可变接收者写回，使外层清理看到写回结果。重复取消不重复清理。清理本身触发 `panic` 时适用 §7.2。
- 挂起状态与热替换的关系见 §10。

**结构化任务**

显式 `import std.coroutines.*` 后可用以下 API。它们在同一空间的任务线程上协作执行。

- `coroutineScope { ... }` 在当前任务中立即以新的 `CoroutineScope` 为接收者执行挂起块。保留块的结果，等该作用域的全部后代清理完毕再返回。没有等待时同步返回。内层作用域不等待外层的其他子任务。
- `CoroutineScope.launch { ... }` 返回 `Job`，`CoroutineScope.async { ... }` 返回 `Deferred<T>`，后者也是 `Job`。两者都把子任务排入就绪队列，执行块各有自己的作用域。块已返回、正在取消或已经关闭的作用域拒绝新工作，返回已取消的句柄，不执行新块。
- `yield()` 主动让出，`delay(milliseconds: Long)` 按毫秒定时等待，非正数立即返回。
- `Job.cancel()` 请求取消，重复调用或任务已结束时无效果。取消父任务会向下取消其全部后代。单独取消子任务不取消父任务和兄弟任务。取消清理由后代向父级完成，清理完才进入终态。
- `CoroutineScope.cancel()` 取消整个作用域。进入该作用域的任务也按等待取消结果的规则退出。
- 同一任务可以被多人等待，也可重复等待。`Job.join()` 只等终态，目标已取消时正常返回。`Deferred<T>.await()` 取得成功结果 `T`，目标被取消时等待者也按取消路径退出，跨任务树等待失败目标也使等待方失败。仅取消等待者不会取消等待目标，父子关系的取消规则仍适用。等待自身或形成等待环时触发 `panic`。
- 任一任务触发 `panic` 或宿主执行失败，根任务失败，取消树中其余任务。失败与取消相遇时保留首次失败。触发 `panic` 的任务按 §7.2 回卷，其他任务各自执行取消清理。返回 `Result.Err` 是正常返回。挂起入口取消时 CLI 的退出码为 1，`panic` 仍为 102。

## 8. 空间、模块、命名空间与可见性

- **空间**：空间是宿主层面的概念（见 [ARCHITECTURE.md](./ARCHITECTURE.md)），YaniKode 感知不到。顶层变量、`object` 单例、已加载的模块都只属于代码所在的空间；代码无法访问其他空间，也无法得知自己在哪个空间。
- **空间内的类型表示**：同一空间内，同一名义类型不能先后具有不兼容的表示。装载或热替换通过整批预检、即将进入初始化时，确定本次引入的类型表示。仅预检失败不作记录；一旦进入初始化，即使随后回滚、旧值全部被回收，也不解除这一约束。
  后续装载（含失败后的同名重装）或热替换若与已确定的表示不兼容，须在初始化前拒绝，改用新空间。表示包括存储字段的名称、类型、顺序和布局、嵌套值的表示、枚举变体及影响类型判定与安全分派的接口约束，不包括普通方法体（见 [B8-12](./adr/batch8/12：空间内名义类型的稳定表示.md)）。
- **模块**：一个 `yaniko.module.yaml` 是一个模块（无 `yaniko.module.yaml` 的单 `.yk` 文件视作隐式单文件模块）；标准库本身是名为 `std` 的独立模块，所有非 `std` 模块默认隐式 `api: true` 依赖 `std`。模块名只用小写字母、数字和 `_`，且以小写字母开头（用户模块名不得为 `std`）。本机私有工具链覆盖写在同级或祖先目录的 `yaniko.local.yaml` 中（不进版本库，仅 CLI 读取，不影响语言语义，见 [B6-2](./adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）。
- **命名空间**：
  - 文件顶部可写一行 `namespace a.b`，每个文件最多一行；不写则属于模块的根命名空间。
  - 命名空间的第一段必须是模块名（如模块 `ui` 只能写 `ui` 或 `ui.xxx`），与目录结构无关。
  - 同一命名空间内的所有文件互相可见，无需 `import`。
- **导入**：`import a.b.Symbol`、`import a.b.*`、`import a.b.Symbol as Alias`；`import` 必须写在 `namespace` 之后、其他声明之前。编译器对每个文件隐式注入 `import std.*`，自动导入根命名空间 `std` 下的全部公开符号（基础类型配套、`AnyRef`、`NativeHandle`、`Boxed`、`Result`、`Pair`、`zeroed`、`Array`、`Slice` / `MutableSlice`、`List` / `MutableList` / `ArrayList`、`Map` / `MutableMap` / `HashMap`、`Set` / `MutableSet` / `HashSet`、`arrayOf` / `emptyArray` / `listOf` / `mutableListOf` / `mapOf` / `mutableMapOf` / `setOf` / `emptyList` 等构造函数、区间步进、作用域函数、`use`、`lazy`、`print` / `println` / `panic`）；`std.<子名>` 子命名空间（如 `std.math`、`std.ffi` 等扩展库）不自动导入，需显式 `import`（见 [B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)、[B6-4](./adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md)）。`Array`、`Slice`、`MutableSlice`、`ArrayList`、`HashSet`、`HashMap` 的 `==` 与 `hashCode` 均按元素内容计算（引用容器的对象身份比较用 `===` / `!==`，见 [B6-3](./adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)）；`listOf` / `mutableListOf` / `mapOf` / `mutableMapOf` / `setOf` 等构造的集合按插入顺序遍历（与 Kotlin 一致），`HashMap` / `HashSet` 的遍历顺序不作保证。具体 API 以 `std/` 源码为准。
- **可见性**：

| 修饰符 | 可见范围 |
| --- | --- |
| `public`（默认） | 所有模块（写入 `.yklib` 导出契约） |
| `internal` | 本模块内 |
| `private` | 顶层声明：本文件；成员：所在类型内部 |

顶层声明、类型、字段、方法和构造器默认公开，实际访问还须能访问所在类型。局部声明仍只在词法作用域内可见。扩展与接收器 Lambda 不因持有接收者而取得其私有权限。显式与隐式接收者按相同规则检查。泛型和内联按原声明及源码访问位置判断，不因生成位置改变。旧代码原本省略的内部权限须显式写 `internal`，见 [B14-4](./adr/batch14/4：默认公开与源码迁移.md)。

宿主按名称和签名直接绑定脚本顶层函数时，只能选择 `public` 导出。`@PublishedApi internal` 不因此对宿主开放。重载按参数类型唯一匹配，随后核对返回类型；不得按声明顺序选择。`main`（§4.2）和测试入口仍走各自的专用规则。脚本向宿主传递闭包、宿主提供 `@Native` 绑定（§9）不等于按名称导出函数。

`public` 声明的签名中不得出现非 `public` 类型。本模块在 `yaniko.module.yaml` 中未标 `api: true` 的私有依赖模块，其符号不得出现在本模块的 `public` 签名、`public inline` 函数体、`public` 泛型（函数与类型）体及 `@PublishedApi internal` 声明中（见 [B5-1](./adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md)、[B6-2](./adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）。

## 9. 内置属性

由编译器直接处理，不经过插件：

| 属性 | 用途 |
| --- | --- |
| `@Native("name")` | 声明由宿主绑定的原生函数（无函数体）或装载期按空间注入一次的顶层只读值 `val`（无初始化器），见 [B8-3](./adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)、[B8-4](./adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md) |
| `@External("user32.dll")` | 声明外部 DLL 导出函数（无函数体），可用 `@External("user32.dll", name = "MessageBoxW")` 指定导出名（省略 `name` 时取函数名）；空间默认禁用，由宿主显式开启，见 [B4-2](./adr/batch4/2：@External直接互操作与原生回调后置.md)、[B6-3](./adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md) |
| `@Pointer` / `@MutablePointer` | 仅用于 `@External` 函数参数，分别按只读指针（`const T*`）或可写指针（`T*`）传递外部兼容纯值类型，或元素为外部兼容纯值类型的 `Array` / `Slice` / `MutableSlice` |
| `@WideString` / `@CString` | 仅用于 `@External` 函数的 `String` 或 `String?` 参数，分别传递临时 UTF-16LE `const wchar_t*` 或零拷贝 UTF-8 `const char*` |
| `@Align(N)` | 提高 `struct` 或存储字段（`struct` / `class` / `object` / `companion` 字段及顶层变量）的对齐；`N` 须为编译期整型常量，取值为 `1` 到 `4096` 之间的 `2` 的整数次幂（小于自然对齐时取自然对齐） |
| `@DslMarker` | 标记一个注解类为 DSL 作用域标记 |
| `@PublishedApi` | 允许 `public inline` 函数体使用该 `internal` 声明 |

`@Native` 与宿主绑定规则：

- **声明范围与可见性**：`@Native("name")` 仅用于无函数体的函数声明与顶层无初始化表达式的 `val`（不支持 `@Native var`，也不得与 `const`、`lateinit` 或 `by` 组合）；`@Native` 声明本身遵循常规可见性（`public` / `internal` / `private` 及 `@PublishedApi`）。
- **宿主绑定类型的公开要求**：凡由宿主直接绑定的自定义类型（`struct` / `enum` / `class`），以及被宿主访问的构造器、字段、属性、方法，均必须声明为 `public`（`class` 未暴露给宿主的内部实现字段与辅助成员仍可为 `private` / `internal`）。模块在执行任何顶层初始化前校验宿主绑定与签名/布局契约，缺失或不匹配时直接拒绝装载；模块装载后才登记或重新登记的宿主类型绑定在登记时立即核对，不匹配则登记失败并保留原有绑定（见 [B8-3](./adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)）。
- **跨界签名与实际值**：先按签名判定每个位置是否允许跨界，再核对实际传递的值。签名不允许时，在编译、解析、绑定或装载时拒绝，不执行函数体；签名允许也不代表任意同大小的值都能传入。无法证明匹配就拒绝（见 [B8-7](./adr/batch8/7：宿主导出调用与闭包签名契约.md)）。
  - **宿主 → 脚本**：宿主调用脚本函数、方法、构造器或闭包的实参，宿主写入的属性值，`@Native` 函数的返回值与 `@Native val`。
  - **脚本 → 宿主**：宿主调用脚本取得的返回值、读取的属性值及脚本传给 `@Native` 函数的实参。
  - **嵌套位置**：可空包装、按值包含的字段和函数返回值保持外层流向，函数参数反转流向，逐层应用。例如宿主提供的 `(Array<String>) -> Unit` 回调由脚本传入数组，`() -> Array<String>` 回调则由宿主返回数组。
- **泛型实参**　具备完整类型证据的泛型实例可双向传递。满足其他跨界要求时，宿主可以回传脚本交出的 `Array<String>`，也可以提供返回该类型的回调。即使数组为空，也不能用 `Array<Item>` 或 `Array<String?>` 代替。签名流向、实际值、所属空间、生命周期和写入权限仍须核验。见 [B10-3](./adr/batch10/3：跨模块契约与宿主准入.md)。
- **不透明宿主资源句柄（`NativeHandle`）**：标准库公开无公开构造器的引用类型 `NativeHandle`，仅由宿主经 `@Native` 创建并交由强类型 `class`（通常实现 `AutoCloseable`）封装管理。`NativeHandle` 属于宿主主动提供的受控能力，不依赖空间的 `@External` 开关（见 [B8-5](./adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md)）。

`@External` 的类型与传递规则：

- `vararg` 在入口接收 `List<T>`，不能用于 `@External` 参数。传递连续元素时应按目标函数的签名显式声明数组或切片和指针传递属性。
- **外部兼容纯值类型**：仅限基础标量（`Byte`~`Long`、`UByte`~`ULong`、`NInt`、`NUInt`、`Float`、`Double`、`Boolean`、`Char`；返回类型另含 `Unit`），以及字段递归全为外部兼容类型的非空 `struct` 与 `InlineArray<T, N>`。含任何 GC 引用（`String`、`class`、闭包）、接口、可空值类型或 `enum` 的类型不得跨过 `@External`（经 `@WideString` / `@CString` 传递的 `String` 与经 `@Pointer` / `@MutablePointer` 传递的外部兼容元素 `Array` / 切片除外）；裸 `String` / `String?` 不得作为未标 `@WideString` / `@CString` 的参数或返回值。
- **句柄、指针与按值 `struct`**：不透明句柄（如 `HWND`、`HANDLE`）与裸指针统一用 `NInt` / `NUInt`（`0` 为空指针）。按值传参或按值返回的外部兼容 `struct` 大小不得超过 16 字节（超出须改用 `@Pointer` / `@MutablePointer`）；`InlineArray<T, N>` 只经 `@Pointer` / `@MutablePointer` 传首地址。
- **`@Pointer` 与 `@MutablePointer`**：
  - 修饰外部兼容纯值类型时：`@Pointer` 可传任意值表达式，修饰可空类型 `@Pointer x: T?` 时 `null` 传 `NULL`、非空传值地址且不写回；`@MutablePointer` 仅修饰非空外部兼容值类型，调用处须为可写左值，调用返回后写回左值。
  - 修饰堆连续数组与切片（仅限元素 `T` 为外部兼容纯值类型）时：`@Pointer` 支持 `Array<T>`、`Array<T>?`、`Slice<T>`、`Slice<T>?`；`@MutablePointer` 支持 `Array<T>`、`Array<T>?`、`MutableSlice<T>`、`MutableSlice<T>?`（只读 `Slice` 不得用于 `@MutablePointer`）。值为 `null` 时传 `NULL`；非空时原地直接传递堆内元素偏移首地址（零拷贝，不走栈拷贝写回，也不要求实参变量本身标为 `var`）。
- **`@WideString`、`@CString` 与 `LastError`**：值为 `null` 时均传 `NULL`；非空 `@WideString` 在调用期生成以 `L'\0'` 结尾的临时 UTF-16LE 缓冲并于返回时释放，非空 `@CString` 直接传 `String` 内部以 `\0` 结尾的 UTF-8 首地址。运行时保证 `@External` 返回清理路径不覆盖当前线程的 Win32 `LastError`。
- **可见性与跨模块**：`@Native` 与 `@External` 函数同样遵循常规可见性（`public` / `internal` / `private` 及 `@PublishedApi`），跨模块调用保持完整参数语义（含 `@MutablePointer` 写回）。
- **作用域内存固定与裸指针辅助（`std.ffi`）**：针对 C 结构体字段内嵌裸指针、原生函数返回裸字符串指针或映射裸地址读写场景，显式 `import std.ffi.*` 后可使用 `memScope { ... }`（提供 `wideString(s)`、`cString(s)`、以及仅限外部兼容纯值类型 `T` 的 `pin(arrayOrSlice)` 与 `pinValue(v)`，返回在当前块内保活有效的 `NInt` 首地址，`null` 返回 `0`；块退出后 `MemScope` 立即失效，再次调用其方法触发 `panic`），以及 `readWideString`、`readCString`、`readBytes`、`writeBytes`（见 [B6-4](./adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md)）。上述 `std.ffi` 能力仅在宿主已为所在空间开启 `@External` 时可用，未开启时调用触发 `panic`。
- **原生函数指针回调（`std.ffi`）**：显式 `import std.ffi.*` 后，可通过 `nativeCallback(fn)`（蹦床槽耗尽时 `panic`）或 `tryNativeCallback(fn)`（返回 `Result<NativeCallback<F>, CallbackError>`）将函数值包装为 `NativeCallback<F>`（实现 `AutoCloseable`，提供 `val address: NInt`、`val isClosed: Boolean` 与幂等的 `override fun close()`；关闭后读取 `address` 触发 `panic`，见 [B8-6](./adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md)）：
  - **签名限制**：`F` 须为非可空、不带接收器的普通函数类型 `(P1, ..., Pn) -> R`（禁止 `suspend`，禁止以未具体化的泛型类型参数绕过，也禁止取未特化的 `::nativeCallback` / `::tryNativeCallback` 函数引用）；所有参数类型 `Pi` 与返回类型 `R` 均须为 `@External` 外部兼容纯值类型（按值 `struct` 大小不超过 16 字节，`R` 另可为 `Unit`）。外部 C 传入的字符串或大结构体指针在回调签名中统一写 `NInt`，并在回调体内配合 `readWideString`、`readCString`、`readBytes`、`writeBytes` 读写；函数类型参数不支持 `@WideString`、`@Pointer` 等互操作属性。
  - **保活与注销契约**：`NativeCallback<F>` 句柄是回调生命周期的所有者。**只要外部 C / Win32 代码仍可能使用某回调地址，YaniKo 代码就必须持续强引用对应的 `NativeCallback` 句柄**（仅保存 `address: NInt` 整数不构成保活；句柄不可达时底层槽位会被 GC 兜底注销）。同步回调推荐配合 `use { cb -> ... }`；长期异步回调（如 `WndProc`）须由生命周期足够长的对象持有句柄，且必须先在外部系统解除注册并确保不再发生调用后再执行 `close()`。
  - **权限、线程与 `panic`**：仅在宿主已为所在空间开启 `@External` 时可用，未开启时调用触发 `panic`。回调默认绑定创建时的注册线程，允许同线程重入，拒绝其他系统线程擅自经回调进入空间。裸 C / Win32 回调内发生未被更内层宿主受保护入口捕获的 `panic` 时，打印源码调用栈并调用 `panic_hook` 后直接终止进程。

## 10. 热替换规则

热替换允许改变行为、增加独立声明，同时保留已有状态和调用契约（[B8-14](./adr/batch8/14：热替换只接受可证明兼容的更新.md)）。只有以字节码加载的模块可以被替换。宿主仅在空间当前活动调用栈上没有 YaniKo 帧的安全点执行替换。AOT 模块可经导入调用新版，不能被热替换。

给现有函数增删 `suspend`、改变形参或返回值中函数类型的挂起能力，均属签名变化。提交前另检查排队待执行的任务块及暂停的调用链，包括待消费结果、待执行清理及其间接依赖。若触及所需版本或无法证明无关，则在物化、构造和初始化前整批拒绝。能证明无关的更新仍按本节处理。恢复状态不迁移。拒绝后可在原位置恢复或取消，依赖解除后可重试。

启动前已取消的任务不再执行任务块。任务结束后，仅由 `Deferred` 持有且未被待执行代码依赖的结果按普通存量值处理。

### 10.1 整批预检

对照当前版本和整批修改后的版本，按声明与依赖契约判定。结果不取决于当前是否有实例、闭包、宿主根或最近一次 GC。即使调用方也在本批中更新，仍须保留既有契约。

| 修改 | 其他契约均满足时的结果 |
| --- | --- |
| 修改普通函数、方法或闭包的实现，调整不影响捕获的局部变量 | 允许 |
| 改变既有密封接口的分支集合或泛型继承关系，使已编译的穷尽性证明可能失效，或破坏既有可见性与访问器契约 | 拒绝 |
| 新增独立类型、普通函数、不改变既有分派的非虚方法 | 允许 |
| 新增顶层项，或只改已有顶层变量的初始化表达式 | 允许。只初始化新增项，已有变量保留原值 |
| 删除已有可执行声明或状态，包括未被外部引用的函数、顶层变量、单例及既有闭包入口 | 拒绝 |
| 改变已有名义类型的表示（§8）、存储字段、枚举变体、宿主绑定契约或已有顶层变量的逻辑类型、种类 | 拒绝 |
| 改变已有函数或成员的逻辑调用签名、最终调用约定、插件隐藏参数或内部类型见证槽的逻辑绑定 | 拒绝 |
| 改变已有类型的实现接口集合、接口槽位顺序或签名、分派映射或相等性兼容契约 | 拒绝 |
| 既有闭包或对象表达式无法唯一对应，或调用、捕获、存储及分派契约不兼容 | 拒绝 |

声明的对应关系与旧值能否复用须分别成立。按声明身份和类型参数位置核对逻辑类型，保留实参、可空性、函数签名等区别，推断类型与显式标注同等对待。复用存储还要核对物理布局。能共享实现、大小相同或已有值恰好符合新类型，都不能代替这些条件。

**匿名声明**须在对应的外层声明内唯一匹配。既有 Lambda 和对象表达式各须有唯一的新版对应项，不能多对一。核对捕获的变量身份、捕获方式、逻辑类型和布局。同一外层中多个同签名、同捕获的匿名声明经插入、重排或改写后若无法区分，整批拒绝。不得仅按出现序号配对。能证明独立新增且不影响既有匹配的声明可以加入。

**依赖**按实际使用方式核对（[B8-2](./adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)）。

- 普通导入按调用契约检查。仅共享调用的泛型实现变化后，下游已有逻辑实例须经重验，仍通过类型检查、共享证明和调用契约检查。
- 下游已嵌入的特化实现、`inline` 展开体、实际使用的默认参数或 `const val` 变化时，受影响的字节码下游须在同一事务中联动重编并替换。若 AOT 下游已嵌入发生变化的内容，拒绝本批。未消费的常量值变化不阻塞替换。
- 继承的默认实参按 [§4.5](#45-interface) 追溯到实际提供表达式的声明及形参位置。显式传值的调用不依赖该位置的默认表达式。

任一模块不兼容、缺少所需绑定或无法证明安全时，在物化、构造和初始化前整批拒绝。旧版继续生效，代数不变。不兼容的修改需要在新空间装载，宿主决定何时重建。不得以回退执行旧函数体或保留已删除状态来放行替换。

### 10.2 执行、提交与回滚

热替换更新同一次装载的执行版本。整批预检通过后，从物化新增 `@Native val` 之前起，初始化与成功提交后按同一份候选视图确定调用目标和顶层状态，包括跨模块调用和宿主合法重入。执行资格仍按 §4.1 判定。

- 已有普通顶层变量与已注入的 `@Native val` 保留当前值，不重新注入或初始化。已有 `object` 与 `companion` 保留初始化状态（含永久失败态）和实例身份。新增项先物化 `@Native val`，再按装载期顺序初始化普通顶层变量。尚未就绪的值按 §4.1 处理。
- 存量对象经接口与 `toString`、`equals`、`hashCode` 等动态分派入口调用新版实现。存量兼容闭包（含函数引用和 `NativeCallback` 持有的闭包）保留原捕获，调用新版实现。兼容的宿主入口与 AOT 导入也跟随新版。
- 全部成功才发布并推进代数。失败时整批恢复原模块槽、顶层变量值、单例槽和初始化状态、绑定与调用目标，代数不变。已按 §8 确定的类型表示不撤销。
- 候选执行期间新建的、本批模块中声明的类的实例，以及本批候选代码创建的闭包，回滚后按 §4.1 的失败来源处理。存量对象和闭包不会仅因参与候选调用而失效。
- 候选初始化期间宿主新取得的函数调用绑定随本批失败永久失效，经其调用返回错误，以后的替换也不会让它重新指向同名函数。替换前已有的绑定恢复到旧目标。
- 候选初始化期间禁止改变活跃任务树。若 `launch`、`async` 会启动子任务，或 `cancel` 会发出新的取消请求，触发 `panic` 并回滚本批，原有任务继续运行。按 §7.4 已被拒绝的启动和无效果的取消保持原行为。
- 回滚不撤销对已有对象字段、数组元素、批次外模块状态的写入，也不撤销宿主操作或外部 I/O。例如 `box` 原来指向字段 `n` 为 `1` 的对象，新增初始化器执行 `box.n = 7` 后发生可恢复的 `panic`，旧代码仍读到 `7`。若只给本批顶层 `var box` 重新赋值，失败后 `box` 仍指向原对象。

## 11. 码风

与 [Kotlin 官方编码规范](https://kotlinlang.org/docs/coding-conventions.html)一致，以下为要点与补充：

| 项 | 规则 |
| --- | --- |
| 缩进 | 4 空格，不用 Tab |
| 行宽 | 不超过 240 列 |
| 花括号 | 左括号不换行（`fun f() {`） |
| 类型、`enum` 变体、注解 | `PascalCase` |
| 函数、变量、属性、参数 | `camelCase` |
| `const val` 与顶层不可变常量 | `UPPER_SNAKE_CASE` |
| 源文件名 | `PascalCase.yk`；只含一个类型时与类型同名，否则按内容命名（如 `ListOps.yk`） |
| 模块名、命名空间 | 小写，模块名可含 `_`，命名空间以 `.` 分段 |
| 尾随逗号 | 多行参数列表、`enum` 变体列表中允许并推荐 |
| 类型标注 | `public` API 写全类型，局部变量能推断就不写 |
