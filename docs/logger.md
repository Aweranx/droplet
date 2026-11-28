# 日志模块 logger

## pipeline

日志系统的主链路分为**初始化配置**与**单条日志写入**两个阶段：

1. **初始化阶段**：通过 `GetRootLogger()` / `GetLogger(name)` 或直接构造 `Logger` 获取日志器实例，设置日志级别、格式模板（`setFormatter(pattern)`），并挂载一个或多个 `Appender`（如 `MakeStdoutAppender()`、`MakeFileAppender(path)`）。
2. **写入与提交阶段**：
   - 业务侧调用 `DROPLET_LOG_DEBUG(logger) << ...`（流式）或 `DROPLET_LOG_FMT_INFO(logger, fmt, ...)`（`printf` 风格）。
   - 宏展开先做**空指针校验**与 **`shouldLog(level)` 级别短路**；被过滤的日志不会构造 `LogLine`，也不会求值后续 `<<` 或格式化参数。
   - 通过过滤后，在栈上构造临时对象 `LogLine`（其内部使用内联 PImpl 存储 `LogLine::Impl`）：构造时采集时间戳、进程运行耗时、线程 ID、协程 ID、线程名、文件名与行号，并将流式输出或 `vsnprintf` 结果写入消息缓冲区 `InlineBuffer`。
   - 完整表达式结束时，`LogLine` 析构（RAII），打包零拷贝视图 `LogRecordView`，经由 `LoggerAccess::Submit()` 交由 `Logger::Impl::submit()` 处理。
   - `Logger::Impl::submit()` 在共享锁下声明栈上 `FormattedRecordBuffer`，调用 `Formatter::format()` 一次性完成格式化，随后将 `formatted_record.view()`（`std::string_view`）依次分发给所有 `Appender`。
   - 各 `Appender::Impl::append()` 先按自身级别过滤，再加独立互斥锁执行底层写入；若日志级别为 `LOG_LV_FATAL`，写入后立即调用 `flushUnlocked()` 将数据从用户态缓冲刷入内核缓冲区。

```text
DROPLET_LOG_*(logger) << ...   /   DROPLET_LOG_FMT_*(logger, fmt, ...)
    │ 宏内判空 + shouldLog(level) 级别短路（未通过直接跳过）
    ▼
LogLine 构造（栈上内联 PImpl，采集时间/线程/协程/文件行号）
    │ 流式经 SmallStreamBuffer / printf 经 vsnprintf 写入消息 InlineBuffer
    ▼
LogLine 析构（RAII）──> 生成 LogRecordView（非拥有视图）
    │ 经 LoggerAccess::Submit() 转发
    ▼
Logger::Impl::submit(record)
    │ 若当前 appenders_ 为空且存在 root_ ──> 回退到 root_->impl_->submit(record)
    │ 否则声明局部 FormattedRecordBuffer（256B 栈上 SBO）
    ▼
Formatter::format(record, formatted_record)
    │ 按预解析的 FormatItem 列表顺序追加字段
    ▼
formatted_record.view()（std::string_view，多 Appender 共享）
    ├──> StdoutAppenderImpl（std::cout.write，FATAL 时 flush）
    └──> FileAppenderImpl  （std::fwrite，FATAL 时 fflush）
```

---

## 架构

模块对外只暴露 `droplet/logger/` 下的少量稳定接口（`log.h`、`logger.h`、`appender.h`、`log_level.h`），内部实现位于 `src/logger/`，按职责划分为四层：

### buffer

定义于 `src/logger/buffer.h` 与 `src/logger/buffer_config.h`，提供日志链路中的低分配字符缓冲基础设施：

- **`InlineBuffer<INLINE_CAPACITY>`**：采用 Small Buffer Optimization（SBO）的追加式缓冲区。内部持有定长栈数组 `std::array<char, INLINE_CAPACITY> inline_` 与堆回退容器 `std::vector<char> overflow_`。写入总长度未超阈值时直接 `memcpy` 到栈数组；首次溢出时将已有数据迁移至 `overflow_`（预留 `max(INLINE_CAPACITY * 2, required_capacity)`）并切换为堆存储，对外通过 `data()` / `size()` / `view()` 提供统一连续视图。
- **`SmallStreamBuffer<INLINE_CAPACITY>`**：继承自 `std::streambuf`，将 `std::ostream` 的 `xsputn()` / `overflow()` 直接重定向到外部持有的 `InlineBuffer`，使流式日志不再依赖 `std::stringstream` 维护额外字符串副本。
- **分级内联容量配置**（`buffer_config.h`）：
  - `LOG_MESSAGE_INLINE_CAPACITY = 128`：单条日志原始消息的内联容量。
  - `PRINTF_FORMAT_INLINE_CAPACITY = 128`：`LogPrintf` 首次 `vsnprintf` 的栈缓冲区容量。
  - `FORMATTED_RECORD_INLINE_CAPACITY = 256`：`Formatter` 输出整条格式化日志的内联容量。

### formatter

定义于 `src/logger/formatter.h` 与 `src/logger/formatter.cc`，负责把 `LogRecordView` 按模板渲染进 `FormattedRecordBuffer`：

- **预解析管线**：构造 `Formatter(pattern)` 时调用 `parse()`，将模板字符串一次性拆解为按顺序排列的 `std::vector<std::unique_ptr<FormatItem>>`。相邻普通字符合并为单个 `LiteralFormatItem`，`%%` 转义为字面量 `%`，支持 `%d{...}` 形式的花括号参数；遇到非法模板（孤立 `%`、未闭合或空 `{}`、未知指令）在构造阶段即抛出 `std::invalid_argument`。
- **零重解析格式化**：每次 `format(record, output)` 只需线性遍历 `items_` 逐项写入 `FormattedRecordBuffer`。
- **默认模板**（`logger.cc`）：
  `%d{%Y-%m-%d %H:%M:%S}.%u%Tthread=%t%Tfiber=%F%T[%p]%T%f:%l%T%m%n`
- **支持的格式指令**：

| 指令 | 含义 | 对应 FormatItem |
| --- | --- | --- |
| `%d` / `%d{fmt}` | 本地日期时间（默认 `%Y-%m-%d %H:%M:%S`） | `DateTimeFormatItem` |
| `%u` | 秒内微秒（固定 6 位前导零） | `MicrosecondsFormatItem` |
| `%r` | 进程启动至今已过毫秒数 | `ElapsedFormatItem` |
| `%c` | Logger 名称 | `LoggerNameFormatItem` |
| `%p` | 日志级别（`DEBUG`/`INFO`/`WARN`/`ERROR`/`FATAL`/`OFF`） | `LevelFormatItem` |
| `%t` | 线程 ID | `ThreadIdFormatItem` |
| `%N` | 线程名 | `ThreadNameFormatItem` |
| `%F` | 协程 ID | `FiberIdFormatItem` |
| `%f` | 源文件名 | `FileNameFormatItem` |
| `%l` | 源文件行号 | `LineFormatItem` |
| `%m` | 日志正文消息 | `MessageFormatItem` |
| `%T` | 制表符 `\t` | `TabFormatItem` |
| `%n` | 换行符 `\n` | `NewLineFormatItem` |
| `%%` | 字面量 `%` | 合并进 `LiteralFormatItem` |

### appender

定义于 `include/droplet/logger/appender.h`、`src/logger/appender_impl.h` 与 `src/logger/appender.cc`，抽象日志的输出目的地，便于扩展终端、文件、网络等不同落盘介质：

- **公开壳类 `Appender`**（不可拷贝、不可移动）：持有 `std::unique_ptr<Impl>`，对外仅暴露 `setLevel()`、`getLevel()`、`flush()`、`sync()`，构造入口由工厂函数 `MakeStdoutAppender()` / `MakeFileAppender(file_name)` 统一提供。
- **内部抽象 `Appender::Impl`**：
  - 使用模板方法模式，在 `append()` 中统一执行：原子级别过滤 -> 加独立 `std::mutex` -> `writeUnlocked()` -> `FATAL` 级别立即 `flushUnlocked()` -> 异常捕获兜底。
  - 区分 **`flush()`**（用户态缓冲区刷到操作系统页缓存：`std::cout.flush()` / `std::fflush()`）与 **`sync()`**（进一步落盘：Linux 下调用 `::fdatasync(::fileno(file_))`，Windows 下调用 `::_commit`）。
- **内置实现**：
  - `StdoutAppenderImpl`：写入 `std::cout`。
  - `FileAppenderImpl`：以 `"ab"` 追加模式打开文件，析构时自动 `fflush` + `fclose`。

### logger

定义于 `include/droplet/logger/logger.h`、`include/droplet/logger/log.h`、`src/logger/logger_impl.h` 与 `src/logger/logger.cc`、`src/logger/log_line.cc`：

- **`LogLevel`**：定义 6 级枚举（`LOG_LV_DEBUG = 1` 到 `LOG_LV_OFF = 6`）及 `ToString` / `FromString` 转换。
- **`Logger` 与 `Logger::Impl`**：管理日志器名称、原子级别 `level_`、只读共享指针 `formatter_`（`std::shared_ptr<const Formatter>`）、`appenders_` 列表以及回退指针 `root_`。
- **`LoggerManager`**：继承 `Singleton<LoggerManager>` 的内部单例，预置名称为 `"root"` 且自带 `StdoutAppender` 的根日志器；`GetLogger(name)` 按名查找或懒创建子日志器，并将子日志器的 `root_` 指向根日志器（当子日志器未挂载任何 Appender 时，`shouldLog`/`submit`/`flush`/`sync` 自动回退到 `root_`）。
- **日志采集入口**：`log.h` 对外提供 `DROPLET_LOG_{LEVEL,DEBUG,INFO,WARN,ERROR,FATAL}`、`DROPLET_LOG_FMT_*`、`DROPLET_LOG_ROOT()`、`DROPLET_LOG_NAME(name)` 以及依赖局部变量 `g_logger` 的快捷宏 `LOG_DEBUG`~`LOG_FATAL`，底层依托 `LogLine` 的 RAII 生命周期与 `LogPrintf` 完成采集。

---

## 优化

### PImpl 隐藏实现架构

`Logger` 与 `Appender` 均采用 **PImpl + 内部 Access 友元 + 工厂函数** 的三段式边界隔离：

```text
Logger / Appender（DROPLET_API 导出类，ABI 稳定）
    │ std::unique_ptr<Impl>
    ▼
Logger::Impl / Appender::Impl（仅前向声明，不导出内部依赖）
    ▲
    │ 唯一友元桥接
LoggerAccess / AppenderAccess（detail 命名空间内部访问门面）
    ▲
    │ 内部调用
LogLine::Impl / GetLogger / MakeStdoutAppender / MakeFileAppender
```

- **PImpl**：向用户隐藏 `Formatter`、`std::shared_mutex`、`std::FILE*` 等实现细节，降低头文件编译依赖并保持动态库 ABI 稳定。
- **Access 友元类**：仅允许模块内部代码（如 `LogLine` 析构时调用 `LoggerAccess::Submit`，`Logger::Impl` 调用 `AppenderAccess::Append`）触及私有实现，避免污染公开 API。
- **工厂函数**：隐藏具体派生类（`StdoutAppenderImpl` / `FileAppenderImpl`）和全局管理器（`LoggerManager`）的构造细节。

### 级别短路与非拥有视图

- **入口短路**：日志宏先判断 `logger` 非空且 `shouldLog(level)` 为真，否则直接跳过整个日志分支——既不构造 `LogLine`、不获取时间/线程信息，也不执行 `<<` 右侧的参数求值。
- **非拥有视图零拷贝**：`LogRecordView` 中 `loggerName_`、`message_`、`threadName_`、`fileName_` 全部使用 `std::string_view`；`Formatter` 格式化完成后，多个 `Appender` 共同读取同一份 `FormattedRecordBuffer::view()`，整条链路避免重复格式化与多余字符串拷贝。

### 自留空间缓冲区（SBO）与内联 PImpl

每条日志都要经历“消息构建 -> 整行格式化”两次缓冲，且 `LogLine` 是每次写日志都会创建的短生命周期对象，因此设计了两层零堆分配优化：

1. **缓冲区 SBO（`InlineBuffer`）**：消息缓冲内联 128B、格式化结果缓冲内联 256B，绝大多数短日志完全在栈上完成，仅长日志回退到 `std::vector` 堆分配。项目基准测试 `test_log_buffer` 对比了 `SmallStreamBuffer + InlineBuffer` 与 `std::stringstream`，短消息场景下耗时显著优于 `std::stringstream`（约快一倍）。
2. **`LogLine` 内联 PImpl**：如果 `LogLine` 像 `Logger` 一样使用 `std::unique_ptr<Impl>`，每打一条日志就会产生一次 `new/delete`。因此 `LogLine` 直接在对象内部预留 1024 字节原始存储区：

```cpp
struct Impl;
static constexpr std::size_t LOG_LINE_IMPL_SIZE = 1024;
alignas(std::max_align_t) std::byte implStorage_[LOG_LINE_IMPL_SIZE];
```

既向头文件隐藏了 `LogLine::Impl`（不暴露 `std::ostream`、`InlineBuffer`、`SmallStreamBuffer` 等内部类型），又让整个 `LogLine` 完整落在调用栈上，热路径零堆分配。

### alignas 对齐、construct_at 与 launder

内联 PImpl 在原始字节数组上原地构造真实对象，需要严格遵循 C++ 对象模型与内存对齐要求：

- **`alignas(std::max_align_t)` 与编译期校验**：声明最大标量对齐保证任意平台（尤其是 ARM 等对非对齐访存敏感的架构）都能高效安全访存；同时在 `LogLine` 构造函数中通过 `static_assert` 静态验证容量与对齐：
  ```cpp
  static_assert(sizeof(Impl) <= LOG_LINE_IMPL_SIZE,
                "LogLine inline implementation storage is too small");
  static_assert(alignof(Impl) <= alignof(std::max_align_t),
                "LogLine implementation requires excessive alignment");
  ```
- **`std::construct_at` / `std::destroy_at`**：相比传统 placement new，C++20 的 `std::construct_at` 与 `std::destroy_at` 语义更清晰、成对管理生命周期：
  ```cpp
  // 构造
  std::construct_at(reinterpret_cast<Impl*>(implStorage_), logger, level, line, file_name);
  // 析构
  std::destroy_at(&impl);
  ```
- **`std::launder`**：通过 `reinterpret_cast<Impl*>(implStorage_)` 访问在 `std::byte[]` 上新建的对象时，用 `std::launder` 获取指向新对象的合法指针，阻止编译器基于旧存储身份做错误的别名优化：
  ```cpp
  LogLine::Impl& LogLine::getImpl() noexcept {
    return *std::launder(reinterpret_cast<Impl*>(implStorage_));
  }
  ```

### 并发控制优化

- **原子级别判断**：`Logger::Impl::level_` 与 `Appender::Impl::level_` 均为 `std::atomic<LogLevel::Level>`（`release`/`acquire` 内存序），热路径级别过滤无需加锁。
- **读写分离锁**：`Logger::Impl` 使用 `std::shared_mutex` 保护 `formatter_` 与 `appenders_`。并发写日志（`shouldLog`/`submit`/`flush`/`sync`）仅加共享读锁，只有修改配置（`setFormatter`/`addAppender`/`removeAppender`/`clearAppenders`）时才加独占写锁。
- **Appender 独立锁与延迟刷盘**：每个 `Appender` 持有各自的 `std::mutex`，不同输出目标互不阻塞；普通日志只写入用户态缓冲而不主动 `flush`，仅 `LOG_LV_FATAL` 强制刷盘，大幅降低系统调用和 I/O 停顿。

---

## logger的实现细节

### formatter 中整数转字符

`AppendInteger()` 使用 C++17 `std::to_chars` 配合栈上 `std::array<char, 24>` 将行号、线程 ID、协程 ID、耗时毫秒数直接转为 ASCII 字符并追加到 `FormattedRecordBuffer`，避免 `std::stringstream` / `std::to_string` 的 locale 开销与堆分配。

### 日期时间按秒线程局部缓存

高吞吐场景下每条日志都调用 `localtime_r`（glibc 中涉及内部锁、时区与夏令时计算，甚至可能触及 `/etc/localtime`）和 `strftime` 开销极大。`DateTimeFormatItem::format()` 使用 `thread_local` 按秒缓存格式化结果：仅当秒数 `current_second != last_second` 时重新转换，同一秒内直接复用缓存字符串（见基准测试 `test_datetime_consume`）。

> 注意：当前缓存 `last_second` 与 `cached_date_time[20]` 是 `format()` 函数内的 `static thread_local`，同一线程下所有 `DateTimeFormatItem` 实例共享该缓存；因此同进程各 Logger 的 `%d{...}` 格式应保持一致（且输出长度需不超过 19 字节），否则不同格式之间会串用缓存。

### 固定 6 位微秒格式化

`MicrosecondsFormatItem` 从 `timestamp_` 中提取秒内微秒数（对负时间戳做 `+1'000'000` 归一化），通过逆序取余手写填入固定 6 字节 `std::array<char, 6>`（前导补 `'0'`），确保时间戳始终为定长（如 `.001234`），便于日志解析与按字典序排序。

### 线程 ID、线程名与运行耗时

- **线程 ID（`GetThreadId()`）**：线程创建后内核 TID 不再变化，使用 `static thread_local const u64` 仅在线程首次调用时发起一次系统调用（Linux `::syscall(SYS_gettid)` / Windows `::GetCurrentThreadId()`），后续直接返回缓存值。
- **线程名（`GetThreadName()` / `SetThreadName()`）**：维护 `thread_local std::string t_thread_name`，初始化时读取系统原生线程名，返回 `std::string_view` 避免拷贝；设置时同步写入 OS（Linux `pthread_setname_np` 截断为最多 15 字节 + `'\0'`）。
- **起服耗时（`GetElapsedTime()`）**：函数内 `static const auto START_TIME = std::chrono::steady_clock::now()` 记录首次调用时间点，返回单调时钟差值。
- **协程 ID（`GetFiberId()`）**：当前 `system_utils.cc` 中返回占位值 `0`，预留给协程模块接入。

### 自定义 SmallStreamBuffer 与 printf 风格格式化

- **流式接口**：`SmallStreamBuffer` 重写 `xsputn`（批量写入）与 `overflow`（单字符写入）；当遇到流结束符 `EOF` 时按标准要求将其转为 `not_eof` 返回而不写入缓冲区。业务层可直接使用 `DROPLET_LOG_INFO(logger) << "id=" << id;`。
- **`printf` 风格接口（`LogPrintf`）**：先在 128 字节栈数组上尝试一次 `std::vsnprintf`；由于 `vsnprintf` 会消耗 `va_list`，调用前通过 `va_copy` 保留副本。若返回值小于栈缓冲区大小则直接写入 `log_line.stream()`，仅当超长时再按精确所需长度分配 `std::vector<char>` 二次格式化。

### 异常安全与无 Appender 回退

- `LogLine::~LogLine()`、`Logger::Impl::submit()`、`Appender::Impl::append()` 均标记 `noexcept`；在可能因堆扩容（`bad_alloc`）或锁失败（`system_error`）抛异常的区域外包 `try/catch (...)`，异常不向外逃逸，失败时直接 `std::fwrite` 错误提示到 `stderr`。
- 子 `Logger` 若未单独配置 `Appender`，`shouldLog`/`submit`/`flush`/`sync` 在释放自身锁后自动委托给 `root_`，确保业务新建命名 Logger 后开箱即用。

### 宏设计与单次求值

`DROPLET_LOG_LEVEL` 与 `DROPLET_LOG_FMT_LEVEL` 利用 C++17 `if` 初始化语句捕获 `logger` 与 `level`：

```cpp
#define DROPLET_LOG_LEVEL(logger, level)                                       \
  if (auto droplet_log_logger = (logger); !droplet_log_logger) {               \
  } else if (const auto droplet_log_level = (level);                           \
             !droplet_log_logger->shouldLog(droplet_log_level)) {              \
  } else                                                                       \
    droplet::detail::LogLine(*droplet_log_logger, droplet_log_level, __LINE__, \
                             __FILE__)                                         \
        .stream()
```

这样即使调用方传入 `DROPLET_LOG_INFO(GetLogger("net"))`，表达式也只会求值一次；同时 `if/else` 结构避免悬挂 `else` 问题，并支持 C++20 `__VA_OPT__(, )` 处理无参格式化字符串。

---

## 总结

`logger` 模块是一个**同步、低分配、强封装**的 C++23 日志系统：

- **低开销热路径**：宏入口级别短路、内联 PImpl 的 `LogLine`、栈上 SBO 缓冲区（`InlineBuffer`）、`SmallStreamBuffer` 替代 `stringstream`、`std::to_chars` 整数转写、`thread_local` 按秒时间缓存与线程 ID 缓存。
- **零冗余拷贝**：`LogRecordView` 与格式化输出均以 `std::string_view` 在组件和多个 `Appender` 间共享，单次格式化多处输出。
- **清晰边界与并发安全**：PImpl + Access 友元 + 工厂函数隔离接口与实现；原子级别、`shared_mutex` 读写分离与 Appender 独立锁兼顾并发与吞吐，仅 `FATAL` 强制刷盘。
- **当前定位**：同步阻塞写模式，尚未引入异步日志队列。

---

## TODO

- **缓冲区复用**：当前每条有效日志都会在栈上构造局部 `FormattedRecordBuffer`，长日志场景仍会触发堆分配，可评估引入 `thread_local` 缓冲复用或 Buffer 池。
- **异步日志支持**：当前为同步写，高并发磁盘 I/O 抖动会直接影响业务线程，后续可增加双缓冲/环形队列异步 `Appender`。
- **修复与细节完善**：
  - `src/logger/log_level.cc` 中 `FromString` 漏写类作用域前缀 `LogLevel::`，且未校验 `value.size() <= 6`（超长字符串会导致 `normalized` 越界写入）。
  - `src/logger/appender.cc` 中 `FileAppenderImpl::syncUnlocked()` 的 Windows 分支误用了旧成员名 `m_file`（应为 `file_`）。
  - `DateTimeFormatItem` 的按秒缓存可与 `format_` 绑定（或按实例/校验格式字符串），避免多格式混用串缓存以及自定义长格式超过 20 字节截断。
  - `GetFiberId()` 当前返回 `0`，后续接入协程模块获取真实协程 ID；并可对接 `config` 模块实现从 `etc/log.yml` 动态装配 Logger。
