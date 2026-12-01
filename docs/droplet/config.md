# 配置模块 config

## pipeline

配置模块负责将分散在系统各处的运行参数统一注册、从 YAML 文件/目录加载，并在值变更时安全通知订阅方。完整链路分为**配置项注册**与**YAML 加载更新**两个阶段：

1. **注册与读写阶段**：业务通过 `Config::Lookup<T>(name, default_value, description)` 注册配置项。配置名先统一转为小写并校验合法字符集 `[a-z0-9_.]`；若尚未注册则在写锁外构造 `ConfigVar<T>` 后写入全局表，若已存在则校验类型名一致并返回已有实例。业务侧随后通过 `getValue()` / `getSnapshot()` / `setValue()` 读写配置，并可通过 `addListener()` 订阅变更。
2. **YAML 加载阶段**：
   - 从目录加载时，`Config::LoadFromConfDir(path, force)` 递归扫描目录下全部 `.yml` 与 `.yaml` 文件（按路径排序保证确定性），检查每个文件的 `last_write_time`；当 `force == false` 且文件未变更时直接跳过。
   - 对单个 `YAML::Node`，`Config::LoadFromYaml(root)` 调用 `CollectMembers()` 对 YAML 树进行深度优先遍历，将层级路径扁平化为 `a.b.c` 形式的键值列表（同时保留中间复合节点与叶子标量节点），逐段转小写并跳过非标量键或非法键名。
   - 遍历扁平化结果，仅在全局表 `s_datas` 中已注册的配置项会被更新（未注册键直接忽略）：直接调用 `var->fromNode(node)` 交由 `ConfigConvert<T>::FromNode(node)` 解析。
   - `ConfigVar<T>::setValue()` 在写锁内对比新旧值（若类型满足 `std::equality_comparable` 且值相等则直接返回），通过原子指针替换发布新快照，最后在**锁外**遍历监听器快照依次执行 `on_change(old_value, new_value)`。

```text
Config::LoadFromConfDir(dir, force)
    │ 递归扫描 .yml/.yaml（排序）+ 校验文件 mtime（未变更则跳过）
    ▼
YAML::LoadFile(file) ──> Config::LoadFromYaml(root)
    │ CollectMembers() 深度优先扁平化（键转小写、校验合法性，保留中间与叶子节点）
    ▼
std::vector<(key, YAML::Node)>       例："test.port" -> 5005, "class.person" -> MapNode
    │ 逐项查全局注册表 LookupFromMap(key)（shared_lock）
    │ 未注册的键 ──> 直接忽略
    ▼
ConfigVarBase::fromNode(node)
    │ ConfigConvert<T>::FromNode(node) 解析；异常统一记日志并保持原值
    ▼
ConfigVar<T>::setValue(new_value)
    │ 写锁内：若 equality_comparable 且 *old == *new ──> 直接返回 false
    ├─ 构造 std::shared_ptr<const T> 并 atomic::store(release) 发布新值
    └─ 释放写锁后：快照 listeners_ 列表，锁外逐个回调 on_change(old, new)
```

---

## 架构

模块头文件位于 `include/droplet/config/`（`config.h`、`config_var.h`、`convert.h`）及 `include/droplet/type_name.h`，实现位于 `src/config/`（`config.cc`、`config_var.cc`、`convert.cc`、`report_error.cc`），整体分为四层：

### convert

定义于 `include/droplet/config/convert.h` 与 `src/config/convert.cc`，负责 `YAML::Node` 与 C++ 类型之间的双向转换，彻底替代旧式字符串 `LexicalCast`：

- **主模板 `ConfigConvert<T>`**：提供 `FromNode(const YAML::Node&)` 与 `ToNode(const T&)` 两个静态接口，在编译期通过 `if constexpr` 按类型分类分发：
  1. `bool`：使用自定义 `ParseBool()` 宽容解析。
  2. `std::string`：直接读取标量文本 `ScalarText()`。
  3. 其他算术类型（整型/浮点型）：使用 `ParseArithmetic()` / `ArithmeticToNode()`（底层基于 `std::from_chars` / `std::to_chars`）。
  4. 枚举类型 `enum`：按底层整型 `std::underlying_type_t<T>` 转换。
  5. 用户自定义类型：借助 C++20 Concepts `YamlDecodable<T>` / `YamlEncodable<T>` 静态断言约束，无缝兼容标准 `YAML::convert<T>`，也支持直接特化 `droplet::ConfigConvert<T>`。
- **容器转换基类与偏特化**：
  - `detail::SequenceConvert<Container>`：用于序列/集合类容器，偏特化覆盖 `std::vector`、`std::list`、`std::set`、`std::unordered_set`（递归调用元素类型的 `ConfigConvert<value_type>`，支持任意多层嵌套）。
  - `detail::StringMapConvert<Map>`：用于字符串键映射容器，偏特化覆盖 `std::map<std::string, T>`、`std::unordered_map<std::string, T>`（校验键为标量，递归转换 `mapped_type`）。

### config_var

定义于 `include/droplet/config/config_var.h` 与 `src/config/config_var.cc`，封装单个配置项的元信息、并发值存储与变更订阅：

- **`ConfigVarBase`**（继承 `Noncopyable`）：抽象基类，擦除具体值类型，使 `Config` 可以用一张异构表统一管理所有配置项。
  - 持有规范化后的 `name_` 与 `description_`（构造时强制校验名称合法性）。
  - 定义核心虚接口：`toNode()`、`fromNode(const YAML::Node&)`、`getTypeName()` 以及监听器管理接口 `removeListener()` / `clearListeners()` / `listenerCount()`。
  - 提供非虚字符串包装 `toString()` / `fromString()`，内部委托给 `toNode()` / `fromNode()` 配合 `YAML::Emitter` / `YAML::Load`。
- **`ConfigVar<T, Convert = ConfigConvert<T>>`**：最终模板子类，真正持有配置值：
  - 使用 `std::atomic<std::shared_ptr<const T>> value_` 保存不可变值快照，提供按值拷贝 `getValue()` 与零拷贝快照 `getSnapshot()`。
  - 提供 `setValue(T)`、`addListener(OnChange)`、`removeListener(id)`、`clearListeners()`、`listenerCount()`。
  - 析构时自动清空监听器，防止悬空回调。

### config

定义于 `include/droplet/config/config.h` 与 `src/config/config.cc`，作为全静态门面类（`Config() = delete`）管理所有配置项的全局生命周期：

- **注册与查询**：
  - `Lookup<T>(name, default_value, description)`：查找或创建配置项；若同名项已存在但类型或转换器不匹配，记录错误日志并返回 `nullptr`。
  - `Lookup<T>(name)` / `LookupBase(name)`：仅查询已注册配置项，不创建。
- **批量加载**：
  - `LoadFromYaml(root)`：从已解析的 `YAML::Node` 更新所有匹配的已注册配置项。
  - `LoadFromConfDir(path, force)`：递归扫描目录并按文件修改时间增量加载。
- **诊断与管理**：
  - `Visit(callback)`：遍历所有已注册配置项（锁内快照、锁外回调）。
  - `ClearAllListeners()`：清空全局所有配置项的监听器。
  - `IsValidName()`、`NormalizeName()`、`Size()`。

### type_name & error

定义于 `include/droplet/type_name.h` 与 `src/config/report_error.cc`，提供跨平台编译期类型识别与统一错误报告：

- **`TypeName<T>()`**：`consteval` 编译期提取类型可读名称（如 `"int"`、`"std::vector<int>"`），用于 `Config::Lookup` 同名异类型校验及错误诊断。
- **错误上报**：
  - `detail::ThrowConvertError(type_name, reason, value)`：统一拼装 `ConfigConvert<type>: reason, value=...` 格式并抛出 `std::runtime_error`。
  - `detail::ReportConfigError(operation, name, type_name, reason)`：通过 `GetLogger("system")` 输出结构化 `ERROR` 日志，保证配置加载或回调失败时问题可定位且不中断主流程。

---

## 优化

### 写时复制（COW）与快照读

`ConfigVar<T>` 不再使用传统读写锁直接保护成员值 `T`，而是将值包装为不可变对象 `std::shared_ptr<const T>` 并通过 `std::atomic<std::shared_ptr<const T>>` 发布：

```cpp
// 读路径：无需获取 writeMutex_，通过 acquire 拿到不可变快照
std::shared_ptr<const T> getSnapshot() const noexcept {
  return value_.load(std::memory_order_acquire);
}

// 写路径：锁外先构造新对象，写锁内仅做比较与 release 发布
auto new_value = std::make_shared<const T>(std::move(value));
```

- 读线程拿到 `shared_ptr<const T>` 后（包括 `toNode()` 序列化期间），即使写线程同时替换了新值，旧对象仍安全存活至所有读者释放，读写互不阻塞、无数据竞争。
- 新值的堆分配与移动构造提前在 `writeMutex_` 之外完成，尽量压缩临界区长度。

### 锁分离与锁外回调

为避免死锁和长耗时回调阻塞配置读写，模块全面贯彻**细粒度锁分离 + 锁内快照、锁外执行**原则：

- `ConfigVar<T>` 将写锁 `writeMutex_` 与监听器锁 `listenersMutex_` 分离；`setValue()` 释放 `writeMutex_` 后再调用 `notify()`，`notify()` 在 `listenersMutex_` 内拷贝 `std::vector<ListenerEntry>` 快照，**释放锁后**再依次执行回调。因此回调函数内部可以安全调用 `getValue()`、`toString()` 甚至 `addListener()` / `removeListener()`，不会产生锁重入死锁。
- `Config::Visit()` 与 `Config::ClearAllListeners()` 同样在全局 `shared_lock` 内快速拷贝 `ConfigVarBase::ptr` 列表快照，在锁外逐项执行用户回调或清理操作。

### 双重检查与锁外构造（LookupOrCreate）

`Config::LookupOrCreate()` 采用读锁快路径 + 锁外构造 + 写锁合并模式：

1. 先加 `shared_lock` 查找全局表，已存在则直接返回并做类型检查（高频重复查找不触发写锁竞争）。
2. 未命中时**不持锁**调用 `create(normalized)` 构造 `ConfigVar<T>`，避免复杂默认值构造占用全局写锁。
3. 最后加 `unique_lock` 执行 `emplace()`；若并发期间已有其他线程抢先插入同名项，`emplace` 保留先到者并返回对应条目，再统一经 `CheckType()` 校验类型一致性。

### 编译期类型名（consteval TypeName）

`TypeName<T>()` 利用 C++20 `consteval` 与 `std::source_location::current().function_name()`（MSVC 下回退 `__FUNCSIG__`），在编译期直接从函数模板签名中截取 `T` 的名称并缓存为 `inline constexpr std::string_view TYPE_NAME<T>`：

- 相比 `typeid(T).name()` + `abi::__cxa_demangle`，**零运行时计算、零堆分配、不依赖 RTTI**，且跨 GCC / Clang / MSVC 输出一致的可读类型名。

### 零分配数值解析与容器预分配

- **数值转换**：`ParseArithmetic()` / `ArithmeticToNode()` 使用 `std::from_chars` / `std::to_chars` 配合 64 字节栈数组，避免 `std::stringstream` / `boost::lexical_cast` 的 locale 锁和动态内存开销。
- **容器转换**：借助 C++20 Concepts `Reservable` 与 `BackEmplaceable`，在 `SequenceConvert` 与 `StringMapConvert` 中自动对支持 `reserve()` 的容器（`vector`、`unordered_set`、`unordered_map`）按 `node.size()` 预先预留容量，减少反序列化过程中的多次扩容拷贝，并按容器能力选择 `emplace_back` 或 `emplace`。

### 文件 mtime 增量加载

`Config::LoadFromConfDir(path, force)` 在进程内维护“规范化绝对路径 -> `std::filesystem::file_time_type`”映射表（受独立互斥锁保护）。当 `force == false` 时，仅当文件修改时间戳发生变化或首次见到该文件才执行 `YAML::LoadFile()` 与 `LoadFromYaml()`，避免重复解析未改动的配置文件。

---

## config的实现细节

### 配置名规范化与合法性校验

- 允许字符集固定为 `"abcdefghijklmnopqrstuvwxyz._0123456789"`，且不能为空串。
- `NormalizeConfigName()` 将 ASCII 大写字母 `'A'..'Z'` 统一折叠为小写，因此配置名**大小写不敏感**（如 `"System.Port"` 与 `"system.port"` 指向同一配置项）。
- 错误处理按场景区分：
  - 编程期调用 `Config::Lookup` 或构造 `ConfigVarBase` 传入非法名属于调用错误，记录日志并抛出 `std::invalid_argument`。
  - 运行期加载外部 YAML 遇到非标量键或非法键名时，记录日志并跳过当前子树，不影响同一文件中其他合法配置的加载。

### YAML 树扁平化规则（CollectMembers）

`CollectMembers()` 按前序深度优先遍历 YAML 树，**既收录叶子节点也收录中间 Map 节点**：

```yaml
class:
  person:
    name: XXX
    age: 107
    sex: true
```

扁平化后会依次产出：`class`、`class.person`、`class.person.name`、`class.person.age`、`class.person.sex`。这样无论业务注册的是整个结构体 `class.person`（`Person`）、映射 `class.map`（`std::map<std::string, Person>`），还是单个标量 `test.port`（`int`），都能在扁平列表中精确命中；同时 `YAML::Node` 序列（如 `logs`）作为非 Map 节点也会整体保留并交付给对应 `ConfigVar`。

### 节点直转与字符串包装

`ConfigVarBase` 以 `YAML::Node` 作为一等序列化载体，而不是先将节点 dump 成字符串再二次解析：

- `LoadFromYaml()` 直接把 `YAML::Node` 交给 `var->fromNode(node)`，避免标量/嵌套容器来回做无谓的 YAML 文本编码与解码。
- 当业务确实需要人类可读文本（如日志打印或文本注入）时，`toString()` 对标量节点直接返回 `node.Scalar()`，对复合节点通过 `YAML::Emitter` 输出；`fromString()` 则通过 `YAML::Load()` 转为节点后复用 `fromNode()`。

### ConfigConvert 类型分发与自定义扩展

- **数值解析细节**：`ParseArithmetic()` 先 `StringUtils::Trim()` 去除首尾空白，允许显式前导 `+` 号；对整型自动识别 `0x` / `0X` 十六进制前缀；要求整个字符串被完整消费（`result.ptr == body.data() + body.size()`），拒绝 `"123abc"` 这类尾部脏数据。
- **自定义类型扩展**：支持两种方式接入任意业务结构体（如 `tests/gtest/test_config.cc` 中的 `Person`）：
  1. 特化 `droplet::ConfigConvert<T>`（推荐，优先级最高，可直接复用容器偏特化构成 `std::map<std::string, Person>` 等嵌套类型）：
     ```cpp
     namespace droplet {
     template <>
     class ConfigConvert<Person> {
      public:
       [[nodiscard]] static Person FromNode(const YAML::Node& node) {
         return {node["name"].as<std::string>(), node["age"].as<int>(),
                 node["sex"].as<bool>()};
       }
       [[nodiscard]] static YAML::Node ToNode(const Person& person) {
         YAML::Node node(YAML::NodeType::Map);
         node["name"] = person.m_name;
         node["age"] = person.m_age;
         node["sex"] = person.m_sex;
         return node;
       }
     };
     }  // namespace droplet
     ```
  2. 提供 `YAML::convert<T>::decode/encode`：主模板自动通过 `YamlDecodable<T>` / `YamlEncodable<T>` 识别并委托。若两者均未提供，将在编译期触发清晰的 `static_assert` 提示。

### 布尔值宽容解析（ParseBool）

`detail::ParseBool()` 在去空白并忽略大小写后，同时兼容 YAML 1.1/1.2 常见布尔写法：

- 视为 `true`：`"true"`、`"yes"`、`"on"`、`"y"`、`"1"`、`"t"`
- 视为 `false`：`"false"`、`"no"`、`"off"`、`"n"`、`"0"`、`"f"`
- 其他任意输入均视为解析失败，抛出转换异常并保持原配置值不变。

### 相等性检查、ListenerId 与回调隔离

- **变更去重**：`setValue()` 使用 `if constexpr (std::equality_comparable<T>)` 做编译期分派。支持 `==` 的类型（内置类型、标准容器、定义了 `operator==` 的自定义结构体）在值未变化时不更新也不触发回调；不支持 `==` 的类型（如 `YAML::Node`）则每次赋值都发布新快照并通知监听器。
- **全局唯一监听器 ID**：`addListener()` 若传入空 `std::function` 直接返回 `0`；有效回调从 `detail::NextListenerId()`（全局 `std::atomic<ListenerId>` 从 `1` 递增，`memory_order_relaxed`）分配唯一 ID。
- **回调异常隔离**：`notify()` 逐个包裹 `try/catch`，单个回调抛出异常只会通过 `ReportConfigError` 记录日志，不会阻断后续其他监听器的通知。

### Meyers Singleton 静态表与目录扫描顺序

- 全局变量表 `GetDatas()`、读写锁 `GetMutex()`、文件时间戳表 `GetLoadedFileWriteTimestamps()` 及保护锁 `GetLoadedFileMutex()` 均采用函数内 `static`（Meyers Singleton），彻底规避不同翻译单元间的静态初始化顺序问题（Static Initialization Order Fiasco）。
- `LoadFromConfDir()` 先通过 `std::filesystem::absolute(path).lexically_normal()` 规范化目录路径，再分别调用 `FSUtils::ListAllFile` 收集 `.yml` 与 `.yaml` 文件（每个后缀组内按路径字典序排序），加载顺序稳定可预期。

---

## 总结

`config` 模块是一个以 **`YAML::Node` 为直接载体、以 `ConfigConvert<T>` 为编译期类型转换核心** 的 C++23 配置管理系统：

- **强类型与易扩展**：利用 C++20 `consteval TypeName<T>()`、`if constexpr` 与 Concepts，天然支持标量、宽容布尔、十六进制整数、枚举、多层嵌套标准容器及用户自定义类型。
- **高并发友好**：`ConfigVar<T>` 通过 `std::atomic<std::shared_ptr<const T>>` 实现 COW 快照读，配合锁分离、锁外构造与锁外快照回调，读路径不阻塞写路径，回调无重入死锁风险。
- **工程健壮性**：配置名统一规范化校验、异常不外泄并统一通过 `system` Logger 输出结构化错误、支持目录递归扫描与基于 `mtime` 的增量加载。

---

## TODO

- **与 logger 模块的配置联动**：仓库中已存在 `etc/log.yml`，但尚未在代码中注册 `"logs"` 配置项及其变更回调来动态创建/更新 `Logger` 与 `Appender`，可基于 `ConfigConvert` 补齐日志配置装配器。
- **配置热更新监听**：目前 `LoadFromConfDir` 需业务主动轮询触发，后续可结合定时任务或 `inotify` 实现配置文件变更自动重载。
- **测试与生命周期管理接口**：全局静态表当前仅支持追加注册，缺乏面向单元测试的 `Reset` / `Clear` 清理接口；且 `Config::Lookup<T>` 与不同 `Convert` 参数组合的自定义转换器入口目前未对外直接暴露模板参数。
- **跨后缀排序一致性**：`LoadFromConfDir` 目前先收集全部 `.yml`（排序）再收集全部 `.yaml`（排序），若同目录混用两种后缀且存在覆盖关系，可考虑合并后统一按路径排序。
